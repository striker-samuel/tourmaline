# ForestCanopy queue profile

The NVIDIA forest entry uses hundreds of compute passes. Most run on the
graphics queue. On the regular PCF flight the render graph counted 386 compute
passes and zero async requests. Enabling EVSM raised this to 395 compute
passes including eight async blur passes. The switch
`TOURMALINE_ASYNC_COMPUTE=0` keeps those requests inline.

## Submission contract

The render graph still uses its existing graphics prefix, compute section
and graphics tail. The RHI records all eligible passes in sorted order
into the retired flight's compute command buffer. The prefix signals the
graphics-to-compute timeline once. An explicit memory dependency between
passes preserves the old chain's ordering, including reads through device
addresses. The graph still owns image transitions and queue-family transfers.
One submission signals the compute-to-graphics timeline. The graphics tail
waits on both timelines before the flight can retire. Overlapping resource
use that would make this split unsafe still selects inline execution.

`RenderGraph::LastQueueStats()` reports compute pass count, requests, dedicated
submits and CPU time including the queue lock. The benchmark log prints
these under `[perf] queues`. The aggregate GPU blur timer includes inter-pass
gaps. The first eight individual timers measure each leg separately. Inline
passes have no compute-queue timer. These counts cover this graph execution
and exclude submissions from other subsystems.

## Measurements

RTX 5070 Ti, cached Release build, 3840×2160 output from 2880×1620,
bilinear scaling, DLSS and AA off. Each row is a 240-frame entry flight
with immediate presentation. Start at `-522.09834,345.46049,-101.87076`
looking along `0.92243,-0.08701,-0.42243` with `--bench-move=1.25`,
`--bench-turn=-2.5` and `--with=terrain`. Keep streaming enabled, exposure
fixed and the pipeline cache warm. Compare within each shadow mode.

| EVSM execution | Compute submits | CPU avg ms | GPU avg ms | Blur ms | Frame p95 ms | Frame p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Previous separate submits | 8 | 2.143 | 19.991 | 0.368 | 21.582 | 22.031 |
| One compute batch | 1 | 2.214 | 19.854 | 0.250 | 21.094 | 21.371 |
| Inline | 0 | 2.049 | 19.894 | — | 21.138 | 22.084 |

A separate Nsight Systems capture counted calls between presents, discarding
25 frames then sampling 100. Median summed CPU time inside the dedicated
queue's `vkQueueSubmit2` calls fell from 135.78 to 22.02 µs per frame.
The p95 fell from 173.47 to 30.00 µs. These are instrumented driver timings.
The end-to-end difference between batching and inline is too small to
establish an overlap benefit. EVSM caster raster cost about 5.6 ms on its
own and the flight missed the 16.67 ms target in all three modes.

## NVIDIA subchannel switches

Nsight Graphics reported 164, 173 and 162 front-end switch commands in
three frames of a separate PCF diagnostic trace using
`fe__output_ops_cmd_subchsw_queue_sync.sum`. The per-event breakdown
points to `GpuSceneRasterBuild` and `GPUSceneCascadeBuild`. Use the frame
counter directly. Event ranges can repeat or overlap. Queue submit counts
cannot measure subchannel switches. The diagnostic trace did not establish
a matched resolution and scoped-barrier comparison.

In separate 4K PCF runs, `TOURMALINE_GPU_SCENE_SCOPED_BARRIERS=1` reduced
the main build timer from 0.0853 to 0.0434–0.0436 ms. Frame p95 was
16.145 ms with global barriers and 16.120–16.135 ms scoped. One scoped
run had a 17.370 ms p99. Keep this option local to the forest experiments
until a matched hardware counter capture and wider scene testing establish
a benefit. See [the barrier experiment](gpu_scene_barrier_hzb_optimization.md).

## Moving scenes and the restart

ForestDescent uses live DDGI. Its dominant synchronization cost was outside
the async compute queue. Each changing instance list went through
`WaitForUploads()`, device idle, a synchronous acceleration build and
descriptor writes for every flight. In Nsight Systems, most of the CPU wait
preceded device idle. The short `vkDeviceWaitIdle` call by itself hid the
cost of draining the graphics submitter.

The swapchain renderer now stages compatible transforms for the next graph
execution. The backend checks the hit material, geometry, opacity revisions,
heap addresses and allocation identities. The first motion allocates
persistent TLAS storage, build/update scratch and mapped instance inputs
per flight. For this 40-instance scene the requested sizes sum to 23,824
bytes per flight, before allocator overhead. The shared initial structure
remains live for earlier readers. Topology changes, resource replacement
and incompatible materials retain synchronous publication.

The acquired slot builds its first TLAS and updates only its own descriptor.
It compares motion against its own last pose. A slot therefore catches up
even if the other slot recorded the final move. The existing maintenance
budget selects a periodic fresh TLAS build in the same graphics command
buffer. An acceleration-build dependency precedes the work and a
build-to-compute barrier publishes it to ray queries. No additional queue
handoff is required.

At the loop transition the camera jumps from the shore to the summit.
The canopy now gathers only its density plane and traverses contiguous
rows of paged data. Large activations use up to three workers plus the
render thread for read-only terrain sampling. The shared file cursor stays
locked during reads. CRC checks and decompression use independent data.
The render thread still uploads and publishes the complete set in the
original order. The Vulkan placement test compares the projected plane
against the original four-channel CPU source.

To reproduce, use the [ForestDescent settings](nvforest_scene.md), set
`TOURMALINE_CONTACT_SHADOWS_STEPS=24`, `TOURMALINE_SSR=1`,
`TOURMALINE_HITCH_LOG=16.67`, and run the cached Release App with
`--bench 9000 --disable_control --with=terrain --no-dlss`. The start
time is zero. Capture frame 7431 for image comparison. For separate
diagnostics, set `TOURMALINE_DESCENT_START=27` and use immediate
presentation. Skip 25 presents then sample 100 for the Nsight Systems
CPU wait data. Use a three-frame GPU Trace starting after 60 frames
for the switch counter, with clocks unaltered.

| ForestDescent at 4K, 0.75 scale | Before | Per-flight refits and placement changes |
| --- | ---: | ---: |
| Mean CPU work | 10.96 ms | 2.26 ms |
| Mean GPU time | 8.91 ms | 8.94 ms |
| Mean frame time | 12.93 ms | 11.23 ms |
| Frame p95 / p99 | 16.25 / 17.05 ms | 14.23 / 16.55 ms |
| Maximum including restart | 64.38 ms | 28.89 ms |
| Frames above 16.67 ms | 219 | 85 |

Both runs used the original forest copy lighting, SMAA T2x, bilinear scaling
and the same 31 bodies with 431 trunk hits. Frame 8879 took 16.94 ms in
the new run, including 7.32 ms to activate the 56 placement tiles. The
largest remaining spike was away from restart. Average absolute RGB channel
difference on frame 7431 was 0.23 on a scale of 255.

Nsight Systems reported median CPU semaphore waits of 13.45 ms before
and zero afterward, with the frame fence now accounting for 11.25 ms.
That fence limits frames in flight. These numbers include GPU backpressure.
The matched Nsight Graphics samples recorded 96, 95, 88 graphics-queue
subchannel switches before and 83, 68, 67 afterward. This is a three-frame
diagnostic on one GPU. Do not extrapolate the percentage to other scenes.
