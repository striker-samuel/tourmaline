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
