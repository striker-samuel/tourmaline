# OpenVR input and stereo presentation for native games

**Proposal for review.** All new flags, types and tests below are proposed.
Merging this document leaves desktop behavior and build dependencies unchanged.

A native game should be able to point at a target, grab it with either hand
and feel a short pulse while seeing the same world through both eyes. The
game owns movement and interaction rules. The host owns SteamVR, tracking,
frame pacing and Vulkan submission. No game includes OpenVR headers.

## Launch policy

Add `TOURMALINE_OPENVR` (CMake, default OFF). When enabled, pin the Valve
SDK revision and license in the dependency installers, load the platform
OpenVR library privately at runtime and stage the loader and license beside
the executable. Stage action JSON and referenced bindings under
`vr/` relative to the executable. Resolve absolute paths independent of
the working directory. Keep public types available in both builds.

Add `GameLaunchOptions::vrMode` and forward it through
[Host.h](../app/src/Host.h) and [PakApp.cpp](../app/src/PakApp.cpp).
An explicit `--vr=off|auto|required` overrides the game default (off).
Reject unknown values before initializing the graphics device.

| Request | Successful startup | Missing build support, loader, runtime, HMD, manifest or compatible GPU |
| --- | --- | --- |
| off | Desktop, no OpenVR calls | Same |
| auto | Tracked input and stereo | Unwind partial startup, log the failed stage once, start desktop once |
| required | Tracked input and stereo | Exit nonzero before game startup with the stage and native error |

Perform existing deployment and catalog checks first. Complete negotiation
before attaching game elements. A desktop retry recreates any partially
initialized graphics state and restores the original camera policy.
Reject explicit VR combined with input tape record/replay or headless
capture before opening a session. Existing tapes cannot represent tracked
poses. Keep Benchmark, editor and the C asset ABI outside this first release.

## What game code sees

Expose a borrowed service through [app::Context](../app/src/Runtime.h).
The desktop implementation always exists. Its frame reports Desktop, all
controls are neutral and haptics return false. Keep the existing
[tour::Input](../engine/include/Engine/App/input.h) key bindings, gamepads
and SDL events independent. A game routes gameplay by frame state and can
keep desktop shortcuts available in VR. Never synthesize mouse clicks.

```cpp
// Proposed declarations in namespace tour. All transforms are rigid.
enum class VrState { Desktop, Starting, Active, Suspended, Stopping };
enum class Hand { Left, Right };
struct VrButton { bool held, pressed, released; };
struct VrPose {
    bool valid;
    glm::mat4 trackingFromDevice;
};
struct VrHand {
    bool connected;
    VrPose grip, aim;
    VrButton grab, select;
    float trigger;
    glm::vec2 stick;
};
struct VrFrame {
    uint64_t sequence;
    VrState state;
    VrPose head;
    VrHand left, right;
};
class VrSession {
public:
    const VrFrame& frame() const;
    bool setWorldFromTracking(const glm::mat4& transform);
    bool pulse(Hand hand, float seconds, float amplitude);
};
```

`ctx.vr()` returns `tour::VrSession&` from game start through stop.
Read the frame during update. Copy values needed beyond that update.
Queries never consume edges or poll devices. A fixed-step game processes
each sequence's edges once, even if it runs multiple simulation steps.
Starting has no usable samples. Suspended keeps the VR camera reserved.

```cpp
// Inside app::GameBehaviour::onUpdate. Helpers belong to the game.
auto& vr = ctx.vr();
const auto& f = vr.frame();
if (f.state == tour::VrState::Desktop) {
    updateDesktop(ctx, dt);
    return;
}
if (f.state != tour::VrState::Active) {
    cancelGrab();
    return;
}
movePlayer(f.left.stick, dt);
vr.setWorldFromTracking(playerRoot);
const auto& hand = f.right;
if (!hand.aim.valid || !hand.select.held) {
    cancelGrab();
} else if (hand.select.pressed && tryGrab(playerRoot * hand.aim.trackingFromDevice)) {
    vr.pulse(tour::Hand::Right, 0.04f, 0.5f);
}
```

The root defaults to identity and persists until replaced. Reject nonfinite,
scaled, reflected or sheared roots without changing the last good value.
Use standing space, metres, right-handed axes (+X right, +Y up, -Z forward).
Convert OpenVR row-major matrices by explicit element assignment into GLM.
Apply the root once to head, hands and eyes. Games implement teleport and
recenter by changing this root. Never reset the user's runtime calibration.

## Input and ownership

1. A host-owned adapter initializes OpenVR as a scene application. Register
   the absolute action manifest with `SetActionManifestPath`. Resolve
   `/actions/game`, both `/user/hand/{left,right}` sources and action
   handles once per session. Ship at least one tested controller binding.
   Define grip and aim as pose inputs, grab and select as boolean, trigger
   as vector1, stick as vector2 and buzz as vibration output. Restrict each
   read and pulse to its hand source. Re-resolve device roles on hotplug.
2. In [app.cpp](../engine/src/App/app.cpp), after event processing and
   before EarlyUpdate, drain VR events, call `WaitGetPoses` once for a
   renderable frame, update the action set once and publish one immutable
   sample for all callbacks. Use the render pose for the HMD and
   `GetPoseActionDataForNextFrame` for hands in the same tracking space.
   Keep the same sequence through both eye renders. Do not block on
   compositor waits while holding a graphics queue lock.
3. Clamp trigger to [0,1]. For stick length r <= 0.15 return zero,
   otherwise multiply the unit direction by min(1, (r - 0.15) / 0.85).
   Positive Y means forward. Zero inactive or nonfinite inputs. An
   unbound action affects only that action and gets a one-time diagnostic.
   A missing required manifest handle is a startup error.
4. Compute edges from consecutive held samples. On disconnection or lost
   input focus, release held buttons exactly once, clear analog values,
   invalidate affected poses and discard queued pulses. Require a neutral
   sample before accepting a held button on startup or reacquisition.
   Invalid individual poses use identity with valid=false. Losing one
   hand must leave the other usable.
5. Accept pulses only for active, connected, bound hands with finite
   duration in (0, 0.5] seconds and amplitude in (0, 1]. Return true for
   an accepted request. Coalesce to the last request per hand per frame,
   flush via `TriggerHapticVibrationAction` after update and report runtime
   failures separately. Never issue calls after shutdown.

## Vulkan and frame lifetime

- Before instance creation, merge and deduplicate the compositor's
  `GetVulkanInstanceExtensionsRequired` list. Use `GetOutputDevice` with
  that instance to select the HMD's physical device. Validate engine
  requirements and merge `GetVulkanDeviceExtensionsRequired` before
  device creation. Reject a mismatched forced GPU. Preserve volk-only
  dispatch. Keep native handles behind a narrow smvk interop boundary.
- While VR is active or suspended, use the existing
  `SetDisableControl(true)` path to suppress the renderer's FPS camera.
  Treat game camera movement as root movement via the new API. Leave
  `manualWorldTiming` independent. Run game, audio, animation and world
  updates once per frame under their existing timing rules.
- Start with two sequential WorldRenderer views at the recommended
  per-eye extent. For eye E compute
  `view[E] = inverse(worldFromTracking * trackingFromHead * headFromEye[E])`
  with `GetEyeToHeadTransform`. Build asymmetric projections from
  `GetProjectionRaw` with the renderer's depth convention and exactly
  one Vulkan Y correction. Cull per eye. Isolate depth, visibility,
  previous matrices and temporal history by eye and frame slot. Disable
  passes lacking stereo-safe history until validated. Share scene uploads.
- Resolve each final color to a distinct single-sample, transfer-source
  capable image. Transition to `VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL`
  after color writes. Queue rendering before compositor access and
  serialize queue use around `Submit`. Supply `VRVulkanTextureData_t` with
  matching instance, device, physical device, graphics queue and family,
  image, dimensions, format and sample count. Match color space to output
  encoding. Submit left and right once each between waits. Never retry
  a partially submitted pair in that frame. Keep images alive through
  compositor use and GPU completion. Verify the pinned SDK's reuse
  contract before enabling image recycling.
- Mirror the left eye optionally. Window resize, minimization and desktop
  vsync must not determine headset extent or pacing. A lost HMD pose or
  compositor focus suspends gameplay input and fresh eye submission.
  Continue polling with bounded backoff, then clear both histories and
  resume on valid tracking and focus. On terminal compositor failure
  request orderly exit with a diagnostic. Do not silently switch cameras
  mid-game. On runtime quit acknowledge the event, stop submissions,
  notify game stop once, drain outstanding work, shut down OpenVR while
  Vulkan handles remain valid, then release images and device.

Reference for the adapter and interop tests is Valve's
[openvr.h](https://github.com/ValveSoftware/openvr/blob/master/headers/openvr.h).
Record the exact header revision with the first implementation PR.

## Delivery and acceptance criteria

These are proposed pass conditions. No hardware results are claimed.
Land the following stages in order. Keep the public launch path disabled
until stereo and lifecycle checks pass together.

### 1. Host contract and deterministic input

Add a scripted backend and a plain C++ Check-based CTest executable
`TestOpenVr` with SDL staging. Run in Windows and Linux CI without SteamVR
or a GPU. Build both option values, compile the game example with fixture
helpers, run `ctest --test-dir <build-dir> --output-on-failure` and retain
the test summary. Require zero failures including existing desktop tests.

| ID | Exercise | Pass condition |
| --- | --- | --- |
| A1 | Off build and enabled build with off request | No loader lookup, unchanged keyboard, mouse, gamepad and tape results, neutral VR service |
| A2 | Inject failure at each launch stage in auto and required modes | Auto starts desktop exactly once, required starts no game and exits nonzero, every acquired resource released once, diagnostic identifies stage |
| A3 | Feed select samples 0,1,1,0 and query twice per update | Press only on sample 2, release only on 4, both readers agree, four samples regardless of eye count |
| A4 | Feed stick lengths 0.15, 0.575, 1.2 and trigger -1, 0.4, 2 | Magnitudes 0, 0.5, 1 and trigger 0, 0.4, 1 within 1e-5, direction preserved |
| A5 | Disconnect a held right hand, swap device indices and reconnect held | One release, invalid right poses during loss, left unaffected, no new press until release and re-press |
| A6 | Send two valid right pulses, an invalid duration and a left pulse while disconnected | Only last valid right pulse reaches backend, invalid requests return false |
| A7 | Request tape replay with VR, then run ordinary replay | First fails before runtime init, second matches existing replay fixture with no live VR events |

### 2. Stereo integration

| ID | Exercise | Pass condition |
| --- | --- | --- |
| B1 | Mock duplicate extensions and two GPUs with the headset on GPU 2 | Required names present once before each create call, GPU 2 selected, incompatible forced GPU rejected |
| B2 | Identity head, eye offsets +/-0.032 m, then translated root and 90 degree yaw | Eye separation 0.064 m within 1e-5 m, midpoint equals transformed head, hand ray hits known target, invalid root rejected |
| B3 | Project asymmetric frustum corners and render labeled left/right markers plus an object visible to one eye | Corners within one pixel of expected edges, correct orientation and eye order, no missing peripheral object or history bleed |
| B4 | Trace 300 successful frames and inject a right-submit failure on the next | 300 updates, 300 waits and 600 ordered submits before injection, no duplicate attempt after error, no image reuse before retirement |
| B5 | Force focus loss, invalid head, recovery and runtime quit | Neutral input during suspension, no stale submissions, fresh histories on recovery, one stop and shutdown, zero later SDK calls |

### 3. SteamVR release check

Run a packaged native sample from a different working directory on each
platform claimed as supported. Attach the commit, OS, SDK and SteamVR
versions, GPU/driver, headset, controller binding, refresh rate, eye
extent, render scale, scene and logs. Mark untested platforms experimental.

- **C1 Interaction.** In a scene with a metre grid, near and far targets
  and a visible hand ray, grab and release ten times per hand. Require
  ten matching events per hand, correct pulse routing, stable floor height
  and correct parallax during lateral movement. Repeat after changing a
  SteamVR binding without rebuilding. Attach paired eye captures.
- **C2 Recovery.** Open and close the dashboard, power-cycle a controller,
  interrupt tracking, minimize and restore the mirror, then quit SteamVR.
  Repeat three times. Require recovery without stuck actions or camera
  jumps on unchanged tracking origin, clean exit and zero Vulkan
  validation errors. Repeat launch with SteamVR unavailable for A2.
- **C3 Timing.** On a declared reference rig and fixed lightweight scene,
  keep the shared pipeline cache enabled. Report first-use and repeat
  runs separately. For a 120-second repeat run require p95 application
  GPU time below 1000 / refresh-Hz ms (11.11 ms at 90 Hz) and fewer
  than 1% dropped or reprojected display intervals combined. Attach
  compositor timing data and CPU/GPU percentiles. Measure separately
  from validation-layer runs. A desktop FPS counter cannot establish this.

## Decisions for reviewers

Approve or amend the opt-in launch policy, standing-space root ownership
and initial controller profile before implementing stage 1. Select the
reference rig and scene before measuring C3. Defer skeletal hands,
custom game-defined action sets, seated origin, live desktop switching,
VR tape serialization and single-pass multiview to separate proposals.
