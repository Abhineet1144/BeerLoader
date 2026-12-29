# Where the graphics driver is slow

Places where the driver, not Beer's own code, was measured to cost time, and what Beer does about each. Details and full tables are in
`performance-progress.md` under the dates given; this file is the short list. Started 2026-12-29.

**PC used:** RTX 4070 Ti SUPER, NVIDIA 610.57.04, Linux. Benchmarks are in `/mnt/hdd2/beer-tools/dispbench` unless noted.

**What "slow" means here.** Nearly all of this was measured on Linux only. It shows that an operation is expensive, not that Windows does
it faster: the same benchmarks have not been run on Windows. Where the cause is a guess, the entry says so.

## Summary (NVIDIA, PC)

| # | Slow spot | Measured cost | Beer's answer | Effect in a game |
|---|---|---|---|---|
| 1 | Compute shader picks its sampler by a computed index | ~2.4 us per dispatch, against ~0.2 | `BEER_BD12_SAMPLER_SETS=1` (opt-in) | PBZ 29.5 -> 41.7 fps; RE8 no gain |
| 2 | One queue waits for another queue's semaphore | ~70 us per wait | `BEER_BD12_MQ_LANES=0,0` (opt-in) | PBZ 42-43.5 -> 45.5 fps |
| 3 | Queues of the graphics family never run side by side | second queue gives no overlap | compute-only / copy-only families | PBZ: 5 ms overlap, no fps gain |
| 4 | Pipelines recompiled although the disk cache has them, when a `VkPipelineCache` is passed | RE8 start-up: 10.7 s of compiling, against 1.1 | `BEER_BD12_PIPELINE_CACHE_NULL=1` (per game) | RE8 save load 4.0 -> 2.3 s together with the copy queue |
| 5 | Every barrier between dispatches | 0.9-1.3 us, against 0.1 without | fewer barrier calls (open) | suspected in RDR2 DX12, not proven |
| 6 | Barrier whose destination includes DRAW_INDIRECT | 4.1-4.9 us | `BEER_BD12_LAZY_INDIRECT=1` (opt-in) | PBZ: no gain, leave off |
| 7 | Large ray tracing pipelines compile slowly | 240 materials: 66 s on one thread | `BEER_BD12_RT_DEFERRED=1` (opt-in) | 10.5 s with up to 12 threads |
| 8 | Some very large or index-clamped shaders compile slowly | 3-24 s for one pipeline | keep generated code stable; clamp per game only | long loads, missing meshes meanwhile |
| 9 | Launches get dearer while the PC's memory is busy | empty dispatch 241 -> 975 ns | none; do not measure while compiling | possible cause of PBZ's slow stretches |
| 10 | Each extra submission | ~6-7 us | batching (in since 2026-12-06) | PBZ +6.6% from batching |
| 11 | Depth and stencil copied as two copies | 0.47 ms per frame in RE8, against 0.23 | one copy for both, default since 12-29 | RE8 about +2.6% |
| 12 | Memory allocation when the card is full | driver refuses instead of moving memory | `BEER_BD12_VRAM_RESERVE_MB=512` (opt-in) | Pragmata, simulated 8 GB card: 41-49 -> 52-59 fps |
| 13 | Submitting empty command lists on a second queue while the main queue works (RTX 4070 Ti SUPER, 610.57.04) | about one stall of ~0.15 ms per frame in RE8 | lists with no commands are not submitted, default since 12-29 (`BEER_BD12_SKIP_EMPTY=0` turns it off) | RE8 159.3 -> 163.9 fps (+2.9%) |

## Notes on each

1. **Computed sampler index** (2026-12-11, 12-13). A fixed cost per launch, the same with 0 or 16 groups. Draws barely pay it (at most ~18 ns).
   The absolute numbers moved after a reboot (2,600 -> 630 ns, and 240 -> 106 for the fixed sampler), so trust the ratio. PBZ has ~3,100
   dispatches per frame. The biggest driver cost found so far, and the only one with a large gain in a game.
2. **Cross-queue waits** (2026-12-13). 100 submissions: 1.5 ms on one queue, 8.5 ms alternating between two queues that wait for each other.
   PBZ makes 71 such waits per frame. A wait on the same queue is free.
3. **No overlap inside the graphics family** (2026-12-26). Drawing 17.5 ms + compute 3.6 ms: 21.1 on one queue, 21.6 on a second graphics
   queue, 17.6 on the compute-only family.
4. **Pipeline cache object** (2026-12-16, 12-26). The code handed over was identical between runs (all 3,328 modules), so this is the driver
   not using its own cache. Not a default: RE9 fell from ~70 to ~60 fps with the switch. Idea, not written: no cache object for the first
   build, cache object for repeats.
5. **Barriers** (2026-12-13, 12-21). RDR2 makes 2,448 barrier calls per frame through DX12 and ~300 with its own Vulkan renderer, and spends
   1.4 ms more outside render passes. The number of calls is on our side (or the game's); only the price of each is the driver's.
6. **DRAW_INDIRECT barriers** (2026-12-13). Clear in the benchmark, absent in a real frame. A reminder that a benchmark cost can vanish in
   a game.
7. **Ray tracing pipelines** (2026-12-26). Build time grows in line with the number of libraries.
8. **Slow shader compiles** (2026-12-03, 12-26). PBZ's largest compute shaders take 3-19 s. With clamped buffer indices one build took 24.5 s;
   why is not known. Any change in the generated code makes the driver compile again, so launch-order differences in Beer's
   output were expensive (PBZ load 22 -> 13 s once fixed; that part was Beer's fault).
9. **Busy system memory** (2026-12-29). Same GPU clock; arithmetic load on the CPU does nothing (246 ns), memory copying does. With a barrier after
   every dispatch there is almost no change (1,249 -> 1,316 ns). Probably the card reads its command stream from system memory (guess).
   Could be hardware rather than driver.
10. **Submissions** (2026-12-13). Another ~6 us for an empty submission that only signals. Removing those in PBZ gave nothing.
11. **Depth-stencil copies** (2026-12-09). The split into two copies was Beer's; the driver just does not combine them. Launches drift by ~4 fps,
    so the gain is likely but not firm.
12. **Full graphics memory** (2026-12-29). Beer has to choose what goes to system memory, because the driver does not move it later. With
    `BEER_BD12_PAGEABLE=1` alone the driver does move memory, 7-10 GB/s of it, and Pragmata was slower still (32-35 fps).

## Suspected, not shown

- **Path tracing grain in RE9** (picture, not speed; 2026-11-28): probably came with driver 610. Proton shows the same grain and looked right in
  July on 595. Not confirmed, the older driver was not tried.
- **NVIDIA on Linux in general:** ComputerBase (2026-12-01, 19 games, Proton) has Windows ahead by 13-20% on an RTX 5070 Ti but only 0-7% on an
  RX 9070 XT. That points at NVIDIA's driver or at how translation layers use it, without saying which.
- **A stall of the separate copy queue in RE9** (November 2026): the queue sat idle with nothing left to wait for. Cause never found.

## Checked and not slow

So nobody chases these again. All on the NVIDIA PC.

- Reaching buffers through descriptor heaps, offsets or raw addresses: within 3% (2026-12-13).
- Texture reads through descriptor buffers against `VK_EXT_descriptor_heap`: equal, 1.95-1.97 ms (2026-12-29). At best ~1 fps in PBZ.
- Rebinding pipelines, 128-byte push constants, indirect dispatch: nothing measurable (2026-12-13).
- Acceleration structure updates in PBZ: 0.82 ms per frame, close to the benchmark's rate (2026-12-13).
- Render area of passes without attachments: no difference from 1440p to 16384x16384 (2026-12-13).
- Shader code quality: dxil-spirv and BSC versions of PBZ's eight hottest compute shaders within 5% (2026-12-13).

## Phones

| Driver | Problem | Beer's answer |
|---|---|---|
| Qualcomm (Adreno) | GPU hangs in RE8 play: indirect draws sharing a pass (fixed on our side), and a particle pass (open; likely no bounds checks on storage buffers) | use Turnip, which runs RE8 without that hang |
| Turnip (Adreno) | Subgroup election wrong when `WavePrefixCountBits(true) == 0`; RE9 hung while loading | `BEER_SPV_ELECT_FIX`, on by default there |
| Turnip (Adreno) | Loses its colour compression unless the image's format list is given | `BEER_BD12_IMAGE_FORMATS=1`: Stray 40 -> 46 fps, RE9 none |
| ARM (Mali, stock) | No BC textures, clip distance, multiple viewports or non-solid fill | our PanVK build has them |
| PanVK (Mali) | Compute arithmetic 6-18% slower than ARM's driver | none |

The iQOO phone also holds its GPU at 59-67% clock for Beer. That is a limit set by the phone maker, not the driver.

## Adding an entry

Give the cost with and without the slow case, the driver version, the benchmark or game, and whether a game got faster. Say plainly if the
cause is a guess. If a game shows no gain, keep the entry and say so.
