# Performance & Benchmark Progress

Goal: make the loader as fast as the hardware allows (absolute numbers, not comparisons with Proton, whose performance
varies from day to day). Primary test game: Onimusha - Way of the Sword, same in-game spot every run.

## How to benchmark

```
tools/bench.sh -n <label> [-s SECONDS] [-e VAR=val ...] "<game.exe>"
```
- Interactive (tty): launch, walk to the spot, press Enter; the next SECONDS (default 30) are measured.
- Non-interactive: `BENCH_DELAY=<s>` seconds after launch (default 45) the measurement starts.
- Output: `~/.beer/bench/<label>.log` (full log), `<label>.window` (measured part), one summary appended to
  `~/.beer/bench/summary.txt`: average fps / frame ms, worst window, host-side section times, barrier and render-pass counts.
- Run-to-run noise at the Onimusha spot is about +/-5 fps; only larger differences are real.
- CPU profile: `BEER_PROF_SAMPLE=wait`, send SIGUSR2 once after loading (start) and once more (dump `/tmp/beer-prof.txt`).
  **Do not use `BEER_BD12_SAMPLE=1` on Onimusha**: it crashes the game at startup (guest SIGSEGV, deterministic, also
  with an -O0 core; open).

## Baseline (Onimusha, RTX 4070 Ti SUPER, i7-12700K, 15 GB RAM)

| Run | Build | avg fps | avg frame | worst frame | note |
|---|---|---|---|---|---|
| oni-O2 | -O2 core | 76.1 | 13.6 ms | 948 ms | includes pipeline compile at load |
| oni-O2b | -O2 core | 71.4 | 14.0 ms | 32 ms | steady |
| oni-mf | -O2 + MF single copy | 77.7 | 12.9 ms | 23 ms | steady |
| oni-base2 | same, 75 s after launch | 78.8 | 12.7 ms | 25 ms | steady (noise vs oni-mf: 1 fps) |
| (scratch) | -O0 core, O2 elsewhere | 78.1 | - | - | last 20 windows; **-O2 gain at this spot: none measurable** |

**-O0 vs -O2 at the Onimusha spot: 78.1 vs 77.7-78.8 fps, no measurable difference.** The game's own code dominates the CPU
(see findings); -O2 should matter more in API-heavy phases (loading, streaming). It stays the default regardless.

Steady-state profile (per frame at ~80 fps): ~640 barriers (58 full ALL_COMMANDS), 92 render passes, ~3300 view creates,
~7000 descriptor copies, 10 ExecuteCommandLists. GPU ~68% busy (not GPU-bound). CPU samples: ~70% guest code, ~20% libc,
~5% loader+BD12, ~4% driver. RAM ~12.7 of 15 GB, swap 3.7 GB in use.

## Fixes made

1. **Loader core built with -O2** (was -O0). See "What -O2 does" below. `Makefile`: `OPT ?= -O2 -fno-omit-frame-pointer
   -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks`. Rollback: `make clean && make OPT=-O0`.
   - loader.c: `__attribute__((used))` on statics referenced only from inline asm (`g_impl_targets`, `g_impl_real`,
     `beer_trace_log`, `beer_trace_ret`, `beer_rtl_unwind_helper`, `beer_raise_exception_helper`); -O2 discarded them.
   - Verified: smoke-cli, vkclear.exe, test-native-loader, test-native-sync, test-ki-dispatcher, Onimusha runs.
   - NOT verified: RE8, RE9, WWM, Stellar Blade, others. Watch for uninitialised variables, stack-layout assumptions in
     the exception-unwind code, timing-sensitive races.
2. **Media Foundation video frames copied twice** (media/media_foundation.c). Frames were read into `frame_data`, then
   malloc+memcpy'd into the sample (~12 MB extra per 4K frame). Now read directly into the sample's own buffer
   (`mf_sample_create_impl(..., adopt)`); audio path unchanged.
3. **tools/bench.sh** added (see above).
4. **Media Foundation: decoders start on first read** (`decoder_lazy`, media/media_foundation.c). At load Onimusha opens ~5 clips
   (5-17 MB, up to 4K) at once but plays one at a time; each open used to spawn a video+audio ffmpeg pair that burst-decoded
   and then idled holding ~650 MB. Measured 25 s into the load: 4 ffmpeg processes, 2.2 GB RSS, 2.5-7.5 cores before; 0
   processes during the first ~24 s after. Same number of video samples delivered (13 in 40 s). Cost: up to ~130 ms before a
   clip's first frame (ffmpeg start-up). `BEER_MF_LAZY_DECODER=0` restores starting at open. **Needs a visual check** (intro,
   title and loading videos start and look right).
5. **Media Foundation: no restart of an unread decoder.** A rewind (`SetCurrentPosition`) of a reader from which nothing was
   consumed keeps the running pair (same stream); a spare pair for looping is only started for a clip that was played.
6. **Stale clip files cleaned up.** Extracted clips (`/tmp/beer-mf-decode-*`, /tmp is tmpfs = RAM) leaked when a run was killed:
   19 files / 309 MB found. Names now carry the owner pid (`beer-mf-decode-<pid>-XXXXXX`); at first use any file whose owner
   is gone is removed. Older-format leftovers are not touched (I deleted the ones on this machine by hand).
7. **Opt-in GPU video decode: `BEER_MF_HWDEC=1`** (ffmpeg `-hwaccel cuda`, NVDEC). Output is bit-identical to the software
   decoder (300 frames of a 4K H.264 clip, per-frame MD5, 0 differences) at ~4.4x less CPU (1.1 vs 4.9 CPU-s per 300 frames),
   and ffmpeg falls back to software for codecs NVDEC cannot decode. First frame is ~0.6 s later (CUDA context), hence opt-in.
   In the game during load: ffmpeg CPU 176-180% vs 250-750%. Not default until tried across games.

## Findings (2026-11-24/25, Onimusha steady state)

- **Pipeline compile is a loading cost only**, not a steady-state cost. Earlier benchmark windows that started at 45-60 s
  overlapped the load phase. A full run: ~17.7k graphics `CreateGraphicsPipelineState` (2.2k unique shader sets), all 3-5 s
  per 2 s window for the first ~40 s, ~1.5 ms each from the driver cache, then 0. Start measurements >= 75 s after launch.
- **No thread is the loader's fault.** Per-thread CPU (/proc/<pid>/task/*/stat) at the spot: one game thread ~100% that never
  blocks (the render/main thread, zero waits in the wait log), ten game worker threads at 50-77%, the rest idle. Samples on
  the busiest threads: ~84% guest code, <2% loader. The GPU is ~68% busy, so the frame is limited by the game's render thread
  CPU time, not by GPU or locks. Whole-process sample split: ~11% attributable to loader functions (biggest: multi-object
  wait 1.9%, LeaveCriticalSection 1.2%, copy descriptors 0.6%, cs_backend 0.7%).
- **Already optimised before this work:** BEER_* `getenv` is cached per call site (platform/beer_env.h), so hot-path getenv
  calls are not a cost.
- **Transparent huge pages tried and dropped:** `madvise(MADV_HUGEPAGE)` on guest allocations >= 8 MiB (THP is in madvise
  mode here and was never requested): 79.2 / 76.5 fps vs 78.8 / 77.7 without, i.e. noise; only ~1.4 GB became huge pages.
  Not kept.
- **Critical section spinning not changed:** `EnterCriticalSection` goes straight to a futex sleep after one `sem_trywait`
  (Windows spins `SpinCount` first). No evidence of contention cost in the render thread's profile, so left alone.
- How to find the busiest thread: snapshot `utime+stime` per task twice, take the delta; combine with
  `BEER_WAIT_LOG=<trigger>` (waits >= `BEER_WAIT_LOG_US` for `BEER_WAIT_LOG_SECONDS`, output `<trigger>.out`).

8. **Case-insensitive directory cache** (`dircache_lookup`, loader.c, used by `resolve_windows_host_path`). A name that did not
   exist with exactly the requested spelling cost an opendir + scan of the whole directory every time; RE Engine probes
   thousands of missing loose files under `natives/STM/`. Listings are now cached per directory and trusted only while the
   directory's mtime/inode/device are unchanged and the listing was read >= 150 ms after that mtime (coarse FS timestamps);
   a directory that changed during the read, is too fresh, is huge (>120k entries) or cannot be read falls back to the old
   scan. Once a path component is known not to exist, the rest are copied through without file-system calls. Opt-out
   `BEER_DIRCACHE=0`. strace -c over the first 45 s of the Onimusha load: getdents64 38,154 -> 270, openat 90,931 ->
   15,966, newfstatat 204,991 -> 163,882 (failing ones ~100k -> 44k). Isolated test (hits, misses, same-tick change,
   deletion, case-colliding names, fresh directory) passes. **Measured CPU and load time did not change** (process CPU at
   40 s: 170 s vs 168 s) - the benefit is mostly for slow or cold file systems (FUSE NTFS, HDD), where each of those
   calls is expensive.

9. **Dedicated heaps are freed on a background thread** (`beer-heapfree`, bd12_device.c `bd12_heap_destroy`). `vkFreeMemory`
   (~1 ms) ran inline on the thread submitting the frame (`com_reap`); a turn in Onimusha frees dozens of streaming heaps in one
   frame. With RT on, 8 frames had `heap-destroy` bursts (mean 61 frees, 54 ms) and averaged 112 ms; after, 1 such frame
   (39 ms). The game-visible usage counters (`g_bd12_heap_live/bytes`, which feed the DXGI budget) are released immediately; an
   allocation that fails with OUT_OF_DEVICE_MEMORY while frees are queued drains the queue and retries before it demotes to
   system memory; the device drains the queue on destroy. `BEER_BD12_SYNC_HEAP_FREE=1` restores inline frees. Smoke test
   through the load (up to 607 destroys per 2 s window, 0 ms inline), no crash, no "VRAM full" fallbacks.
10. **New profiler counter `pso-vk`** (time inside `vkCreateGraphicsPipelines`, in the `[BD12 PROF]` line and `[HITCH]` lines).

## GPU / stutter investigation (Onimusha, 2026-11-25)

- **The GPU is not the limit; it is starved.** In the heavy scene (RT off 23-40 fps, RT on 22-43 fps) the GPU sat at P0, 2700 MHz
  (max 3120), no throttle reason, but only 60-74% utilised and ~100-130 W (the card draws 250 W+ when saturated).
- **Slow frames are mostly sustained 40-45 ms frames, not spikes** (RT off: 2085 of 2342 slow frames had no pipeline compile).
  The render thread's own CPU time in them is only ~10-20 ms and it waits ~3 ms in guest waits, i.e. the rest is blocked
  somewhere not yet attributed (suspect GPU/driver/Streamline pacing). Next: per-pass GPU timing (`BEER_BD12_GPU_PROF`, which
  caused device loss on Onimusha on 2026-11-14; untested since).
- **Hitch causes found:** (a) heap-free bursts -> fixed by item 9; (b) **pipeline-creation bursts**: the game creates 90-146
  pipelines inside one frame in gameplay (RT on) and the render thread waits (up to 143 ms) on the game event
  `0x60000221` (caller RVA `0x145051326`); (c) loading-phase frames of 100-300 ms.
- **Pipeline creation costs 3.5 ms each and 95% of that is the NVIDIA driver** (`vkCreateGraphicsPipelines`, 17k calls = 61 s
  of CPU per load). Shader translation is negligible. Beer's default for NVIDIA is "in-memory VkPipelineCache, repeat builds from
  the driver's shader disk cache" (`use_pipeline_cache_blob`); the driver cache (`~/.cache/nvidia/GLCache`, 744 MB here) serves
  hits at ~3.5 ms.
- **With Beer's persistent pipeline cache (`BEER_BD12_PIPELINE_CACHE=1`) a warm run costs 0.33 ms per `vkCreateGraphicsPipelines`
  (10x) and total pipeline time during load drops 64 s -> 12 s**; the Onimusha blob is 207 MB
  (`~/.cache/beer/pipelines-10de-2705-988e4100-OnimushaWotS.exe.bin`, or under `BEER_CACHE_DIR`). Not made the default: an earlier
  decision avoided blobs after RE9's reached 1.1 GB and a save froze the game (now a background saver thread). Options: per-game
  env, or default-on with a size cap. **Gameplay effect not yet measured** (needs a warmed cache for the stuttery spot).
- Housekeeping: the root disk was 93% full (7 GB free) when the cache blob was written; `make test-d3d12v` does not link
  (its source list lacks bd12_live/bd12_canary/dxil caps; pre-existing).
- **Locks (futex traffic, critical-section spinning) will be done in a fresh working tree with no other changes**, as requested.

## Onimusha vs Windows, 2026-11-29 (maxed, DLAA, 1440p)

Reference: a YouTube run on 4070 Ti SUPER + i7-13700KF (5.3 GHz, 32 GB+): 79-80 fps, GPU 99%. Here (12700K, 15 GB):
~66-70 fps, GPU 79-83%, so CPU-bound.
- No thread saturated (main ~86%, ~10 job workers 48-72%); ~154k voluntary context switches/s in the game.
- Beer's SIGUSR1 dump caught 9 workers in Enter/LeaveCriticalSection at one game site (RVA 0x47ffda1): Beer stored
  InitializeCriticalSectionAndSpinCount's count but never spun. **Fixed: EnterCriticalSection now spins** (the section's
  count, low 24 bits, capped 8000; 1000 when none; `BEER_CS_SPIN=<n>`, 0 = old behaviour). First attempt deadlocked at
  start-up (the uncontended trywait took the lock, then a second trywait failed and slept): fixed, `have` flag.
- `BEER_WAIT_LOG` (US=0, 3 s) breakdown: ~100k handle waits/s, all `WaitForSingleObject` on one event per job worker
  (0x60000283..28a) from game RVA 0x47e4884, median 8 us; SRW ~20k/s (1-3 us); critical sections 10/s after the spin.
- CPU idle states here: C6 220 us, C8 280 us, C10 680 us exit latency (profile "performance", EPP performance).
- **Event spin before sleeping (`BEER_EVENT_SPIN=<pauses>`, opt-in)**: worker sleeps 13-15k -> 1-3k/s each, system
  context switches 311k -> 131k/s, but fps unchanged (67-69) and worker CPU 65% -> 86%: not the limiter, left off.
- Remaining limiter: the main game thread (~86% busy; 2026-11-25 profile: ~84% guest code, <2% loader). The
  13700KF is ~10-15% faster per core than the 12700K (clock + Raptor Lake L2), which covers most of 80 -> 68. Not
  confirmed (no Windows run on this CPU). Also: 15 GB RAM, swap 3.5/4 GB used (Onimusha 1.3 GB swapped) - not hurting
  in the sampled window (1 major fault / 5 s).

## RE9 hitch attribution (2026-11-27; Windows parity at 120 fps, everything high / 1440p / PT / DLSS B / FG 2x)

Tools added (diagnostic only, no behaviour change): `[HITCH]` lines now end with `| this thread: cpu=..` (exact thread CPU
time and the BD12 sections run by the presenting thread itself), `[SLOWPSO]` lines for compiles over 100 ms (kind, sizes,
translate vs Vulkan ms), `BEER_BD12_HITCH_SYSCALL=1` (a thread samples `/proc/self/task/<tid>/syscall` every ~0.5 ms and the
hitch line lists the top states and the futex address), and `[LOCKS]` lines with Beer's device lock addresses. `BEER_BD12_HITCH`
now also totals critical-section / SRW / condvar / WaitOnAddress waits in `waited=` (before only handle waits and sleeps).
The profiler counters are no longer written when profiling is off. While the presenting thread waits on a guest critical section
the hitch line also shows `cs-owner(tid= rip= futex=)`: the holder's host tid, the guest return address of the Enter that took
the lock, and what the holder thread was doing meanwhile (sampled states, and the futex address it blocks on).

- **Cold vs warm:** the 0.7-3.3 s stalls (one thread compiling 1-35 big compute pipelines, 100-430 ms each, in `vkCreateComputePipelines`)
  only happen when the driver cache is cold; a warm run has no compile over 100 ms (0 `[SLOWPSO]`).
- **Warm-run hitches (frames over 20 ms) are not Beer CPU work.** The presenting thread uses 1-8 ms CPU in them; the rest is
  waiting. With the extended wait accounting only 5 of 691 hitch frames have more than 10 ms unexplained (before: 87 of ~340).
  Waits: game events `60000221`/`60000252` (frame/GPU pacing, ~2.5 s of longest-waits), a guest **critical section** at
  `0x37e24348` (not a condvar; callers RVA `0x1453c69b1`, `0x140378484`; ~50 frames, 6-14 ms each, up to 99 ms in single frames,
  while streaming 100+ resources/frame) and a condvar `7ffe841e11c8` (12 frames, ~22 ms each).
- **The holder of `0x37e24348` is another game render-job thread (one fixed tid per run, took the lock from `0x140378484`), and it
  is blocked in a `futex` (660 of 664 sampled ms) while holding it.** It records no guest wait of 0.5 ms or more (BEER_WAIT_LOG),
  so it is blocked on a host-side lock inside Beer (not a guest wait object): the same kind of lock stall the presenting thread
  then inherits through the game's critical section.
- **Holder's futex (re9-hitch12, 38 frames with `cs-owner`):** always one holder thread, always entered from `0x140378484`
  (once from `0x7ffff5108e32`, a loader/host return address), blocked in `futex` on `0x55555b10c798`/`0x55555b10c79c` (the two
  halves of one glibc `sem_t`; in the loader's brk heap). Waits it caused: ~450 ms in 28 frames of 6-16 ms. **It is not any Beer
  BD12 lock**: the `[LOCKS]` addresses (submit_barrier/view/zero, heapdb, device submit/defer/grave/wait) are in a different
  region (`0x5555662...`), and BD12 heap/resource creation times in those frames are ~0. The same address shows up as the
  presenting thread's own futex in other frames, so it is a shared semaphore. Likely another guest synchronisation object
  (nested critical-section backend `CsBackend.lock`, event or semaphore) whose wait is not recorded: this thread has no timed
  wait of 0.5 ms or more in the BEER_WAIT_LOG window, so some blocking path in the loader does not go through `wlog_add`
  (candidates: `sem_wait` paths in critical-section slow path variants, the SRW/WaitOnAddress/keyed-event code, or host helpers).
- **Not found:** the producer that would unblock the holder. Dead ends so far: BD12 locks (excluded by address), PSO compiles
  (0 `[SLOWPSO]` in warm runs), CPU load of the presenting thread (1-8 ms), wait-log correlation (idle worker-pool waits span
  everything, so overlap matching alone is noise; match on the holder's tid).
- **Resolved (2026-11-27, runs re9-hitch13..16): the holder is not blocked on a Beer lock.** Its futex `0x55555b10c798/79c`
  lies in the loader's static `g_events` table (event #594 = handle `0x60000252`; `0x55555b10ad94` is #545 = `0x60000221`):
  the two addresses are the two group slots of that event's `pthread_cond_t`. Hitch lines now print the handle
  (`futex=0x..(handle 60000252)`, via `beer_futex_handle`). So the chain is: holder takes the game lock at `0x140378484`,
  waits for GPU fence event `0x60000252`, presenting thread waits for the lock. The earlier "no wait recorded" was wrong.
- **Fence wait split (`BEER_FENCE_LATENCY=5`, now also prints when the game called Signal, how long Beer held it, the event,
  and `[FENCE HOLD]` lines for every queue Wait that held its queue >= 5 ms, with the Signal's queue type and host tid):**
  | event | waiter | Beer held the Signal | GPU time after submit |
  |---|---|---|---|
  | `0x60000252` | lock holder | 0.0 ms (never) | 8.5 ms median |
  | `0x60000253` | presenting thread | 0.0 ms median | 11.2 ms |
  | `0x600002ce` | presenting thread | 22.7 ms median | 2.6 ms |
  `0x2ce`'s Signal is held behind a cross-queue Wait (direct waits on compute 4.5k times, compute on direct 3.2k, direct on
  copy 2.9k, direct on a CPU Signal 1.4k per ~2 min). Beer releases held work 0.1 ms after the awaited Signal is submitted
  (later "releases" are Waits queued behind another Wait); the awaited Signals come 10-30 ms late because their submitting
  threads (direct submitter, two compute submitters; not the lock holder) sit in `Sleep(1)` loops and waits on `0x60000221`
  (GPU fences) first. The whole chain ends in GPU fence completion.
- **Beer-vs-Windows difference found: every D3D12 queue runs on ONE Vulkan queue by default.** RE9 creates 3 direct, 2 compute
  (one at priority 10000 = HIGH) and 1 copy queue; the log shows all `-> Vulkan queue 0`. Separate queues exist only behind
  `BEER_BD12_MULTI_QUEUE=1`. On Windows the compute/copy queues overlap graphics; here their work (and every fence after it)
  waits behind all graphics work queued before it, which fits the GPU at 60-74% busy while CPU threads wait on fences. The
  older note "RE9 uses no async compute" (beer-loader-progress.md, 2026-11-12) no longer holds at these settings: compute
  queues signal thousands of times. Multi-queue faulted on RE9 then (Xid 31/109, believed to be the start-up race).
- **Next:** measure `BEER_BD12_MULTI_QUEUE=1` at this spot (risk: GPU fault/hang as before); if it helps, fix the multi-queue
  race instead of keeping one queue. Logs: `/mnt/hdd2/beer-trace/re9-hitch13..16-20261127.log`.
- **Multi-queue attempt (re9-mq17, 2026-11-27):** hung during start-up at frame ~778 (title/loading, before gameplay).
  No new Xid in the kernel log. SIGUSR1 dump, twice 4 s apart, unchanged: lane 0 submitted=retired=8680, lane 1 8674/8674,
  **lane 2 (copy) submitted 8683, retired 8681**, no queue holding work on the CPU. So two copy-lane submissions never
  finish on the GPU, i.e. a GPU-side stall on the copy queue, not a CPU deadlock. Fits the 2026-11-12 multi-queue faults.
- **Reproduced (re9-mq18, `BEER_BD12_FLIGHT_RECORDER`, auto-dump script):** start-up again, lane 2 submitted 19397 /
  retired 19396, lanes 0/1 fully retired, nothing held on the CPU. Flight files: `/mnt/hdd2/beer-trace/mq18/hang-copy/`.
  **The stuck copy-lane submission 19397 has NO waits and no command buffers**: it only signals game fence
  `0x55556708a9c0` = 1441 (it signalled 1440 at 19389) plus the lane-2 retire value. 19396 (signal `..a9f0`=1441) completed.
  So the "waits on a value nobody signals" guess was wrong. A signal-only submit on an idle queue not completing points at
  (a) the timeline value not being above what the semaphore already has (another path signalling `..a9c0` without
  `bd12_fence_claim`, e.g. a host/CPU signal or a shared/imported semaphore), or (b) the driver's copy-queue channel being
  stuck from earlier work. Next: log every signal of that fence (queue, lane, value, CPU or GPU) and
  `vkGetSemaphoreCounterValue` of it at the hang; also try the copy lane on queue 0 with compute on 1 to split (a)/(b).
- **Correction: 19397 is not wait-free on the GPU.** `bd12_queue_submit` adds a hidden wait on the heap zero-fill timeline
  (`device->zero_sem`, value `zero_submitted`) to every submission on a non-main queue; the flight recorder does not
  list it. The SIGUSR1 dump now prints `[STACKS] bd12 heap zero fill: recorded= submitted= completed=`: if completed <
  submitted at the hang, the copy lane is stuck on that wait (zero fills go to queue 0 via `bd12_zero_flush`; note that
  function sets `zero_submitted` even when its `QueueSubmit2` fails). Values advance correctly (`zero_recorded =
  zero_submitted + 1`). Rerun: scratchpad `mq18.sh` (multi-queue + flight recorder + auto dump/kill on 16 s without submits).
- **Hang narrowed (re9-mq19..23):** zero fill ruled out (recorded = submitted = completed). Fence timelines of every pending
  submission are below their signal values, so no out-of-order signal. GPU checkpoints on all queues (`bd12_ckpt_dump` now
  queries every queue): every queue reached BOTTOM_OF_PIPE of its last command, i.e. **idle, no spinning shader**, yet
  lane 0 stops at a submission whose only recorded wait is already satisfied and lane 2 at a copy submission with no
  recorded waits. So there is an unrecorded dependency or a driver-side stall. **Compute separate + copy on queue 0
  (`BEER_BD12_MQ_LANES=1,0`, new diagnostic override) does not hang** (two runs, reached gameplay): the hang needs the
  separate copy queue. Remaining suspects: presenter submissions on queue 0 waiting on binary `image_available`, sparse
  binds on the copy lane (`com_bind_sparse`, not in the flight log), driver behaviour of the copy queue.
- **Perf with compute on its own queue (re9-mq24 vs re9-hitch16, same diagnostics, same area):** fence waits improve a lot
  (`0x600002ce`: held 21.6 -> 0.0 ms, wait 24.5 -> 11.0 ms; `0x60000253` wait 20.2 -> 6.8 ms; `0x60000252` unchanged
  ~8 ms), but **fps and hitches do not** (gameplay windows mean 98 -> 108, median 77 -> 72; frames > 50 ms 27 -> 24,
  > 30 ms 58 -> 75; user: "similar to before"). So the single-queue fence latency is real but is not what limits fps or
  causes the remaining hitches. Next lead: what the presenting thread does in the >30 ms frames of re9-mq24.
- **Multi-queue "hang" is a GPU fault (2026-11-28, re9-mqA..D):** the freeze is device loss, not a stall. An empty kick
  submission at the freeze returns `VK_ERROR_DEVICE_LOST` (`BEER_BD12_HANG_KICK=1`), and the kernel log has **Xid 32**
  (corrupted push buffer) in every run, preceded in C and D by **Xid 69** (graphics class error, class `c997`, method
  offset `0x1b0c`, data `0x90100369`, error code `0xc`), always on channel `0x14`. Beer only notices in the fence waiter
  ("device lost during BD12 fence waiter"), so the game just stops.
  - **Copy alone on its own queue faults** (`BEER_BD12_MQ_LANES=0,2`); compute alone does not (runs 23/24). So the
    trigger is copy-queue work on a second VkQueue of the graphics family.
  - **Ruled out:** sparse binds (`BEER_BD12_SPARSE_LANE=0`, new, still faults), zero-fill wait, out-of-order timeline
    signals, a spinning shader (checkpoints), in-flight command list frees (new `[BD12 MQ]` check: 0 hits), queue use
    without its lock (all non-BD12 submits go to queue 0; lane submits are locked).
  - The first submission that never starts (run 22, 32006) is a plain mip-chain upload: six copy-buffer-to-image ops,
    512x256 down to 16x8, 1 byte/texel (BC-compressed). The same uploads run fine on queue 0.
  - Leads: (1) image layout/state assumptions recorded on the copy list while the direct queue uses the same image
    concurrently; (2) block-compressed / tiled (reserved) destination images on a second channel; (3) vkd3d-proton puts
    D3D12 copy queues on a transfer-only queue family, not a second graphics queue. Validation layers
    (`vulkan-validationlayers`, not installed) would check (1).
  - Practical state: compute-only multi-queue works (`BEER_BD12_MULTI_QUEUE=1 BEER_BD12_MQ_LANES=1,0`), gives no fps gain.
  - **ROOT CAUSE (fixed): MangoHud.** `MANGOHUD=1` is set in this desktop session, so its implicit Vulkan layer runs.
    Inside `vkQueuePresentKHR` it records and submits its overlay drawing itself, on a graphics queue it picks (here
    queue 2), without Beer's queue locks. With the copy lane on queue 2 that raced BD12's copy submissions on the same
    VkQueue (externally synchronized) -> corrupted push buffer (Xid 32/69) -> device lost. Compute-only worked because
    queue 2 was then unused. Evidence: validation `UNASSIGNED-Threading-MultipleThreads-Write` on the non-zero queue and
    swapchain-image barriers on it; Beer's own per-queue tracer (`BEER_VK_QUEUE_TRACE=1`) saw no Beer-vs-Beer overlap;
    `DISABLE_MANGOHUD=1` makes the copy split run clean (186 fps windows, no Xid).
  - **Fix:** `beer_vulkan_queue_lock_present()` (vulkan_context.c) holds every queue lock across present when more than
    one queue exists and an overlay library is loaded (MangoHud, OBS vkcapture, Steam overlay; detected with
    `dlopen(RTLD_NOLOAD)`, logged as `[VULKAN] overlay layer ... loaded`). `BEER_PRESENT_LOCK_ALL=1/0` forces it. Not
    done always because a FIFO present can block for vblank and would stall the other queues. Verified: full multi-queue
    (`BEER_BD12_MULTI_QUEUE=1`, compute on 1, copy on 2) with MangoHud on runs without faults (re9-mqG).
  - The Vulkan validation layer (1.4.341) crashes inside itself on RE9 after a short while; usable only for the first
    seconds.
- **Multi-queue test matrix after the fix (2026-11-28, all with `BEER_BD12_MULTI_QUEUE=1`, compute on 1, copy on 2):**
  | game | launch | result |
  |---|---|---|
  | RE9 (same area as run 16, HITCH+FENCE_LATENCY) | manual, MangoHud on | no fault; median gameplay window 76.9 -> 95.5 fps, mean 98 -> 109; fence waits 0x253 20.2 -> 7.5 ms, 0x2ce 24.5 -> 7.9 ms (0 held); frames > 50 ms 27 -> 24 (one run each) |
  | Onimusha (bench.sh at the spot, warm cache) | manual, MangoHud on | no fault; 62.9 -> 63.8 fps (noise), worst window 54.4 -> 59.8, worst frame 34 -> 31 ms |
  | RE8 (~20 min, area transitions) | manual, MangoHud on | no fault, 597 windows |
  | Ghost of Tsushima | manager-equivalent (`manager_launch.py`), MangoHud off | no fault, 100 windows, median 130 fps |
  Note: the manager disables MangoHud by default (`MANGOHUD=0 DISABLE_MANGOHUD=1`), so manager launches never hit the
  overlay race; manual shell runs inherit `MANGOHUD=1`. Onimusha's 63 fps here (manual launch, not manager env) is below
  the 78-79 of 2026-11-25; not investigated.
- **RE9 120 fps goal, where it stands (2026-11-28, manager-equivalent launches, multi-queue default):**
  - Frame generation works: with DLSS-G active there are exactly 2 presents per rendered frame (NGX feature 11
    evaluations track ray reconstruction 1:1; `[NGX] EvaluateFeature` now prints every 600). The ~75 fps shown =
    ~38 rendered + 38 generated. Windows 120 with FG 2x = ~60 rendered.
  - **GPU-bound now:** 98% utilisation, 221-223 W, 2685 MHz for the whole session (single-queue era: 60-74%, 100-130 W).
    So the gap is GPU time per rendered frame: ~26 ms here vs ~16.7 ms implied on Windows (~1.6x).
  - **Barriers ruled out:** 99.3% of full barriers (~7,500 per 2 s window, ~84 per rendered frame) are D3D12 aliasing
    barriers (`cl_barrier`, found with new `BEER_BD12_FULL_SITES=1`). None could be skipped by vkd3d-proton's rule (all
    involve placed or NULL resources). Dropping them entirely (`BEER_BD12_ALIAS_BARRIER=none`, unsafe diagnostic):
    full barriers 7,500 -> 11 per window, fps unchanged (75). Default stays the full drain; `=narrow` = vkd3d-proton's
    version, no measured gain.
  - **Also ruled out by measurement:** BLAS/AS builds (`BEER_BD12_AS_FREEZE=1`, diagnostic: every BLAS built once and
    never again -> 81.7 fps, same as normal; the GPU profiler's per-op timestamps had inflated them to ~25%), VRAM spill
    (13.8 of 16 GB used, under budget, no heaps in system memory), frame generation cost (FG off: 45.9 rendered fps =
    21.8 ms; FG on ~38-41 rendered = ~25 ms, so FG + its CUDA path cost ~3-4 ms per rendered frame, normal for DLSS-G).
  - Translation is already the fast configuration (SSBO raw buffers, scalar layout, NV raw access chains, new
    structurizer); root push + descriptor buffers is required for RE9/RE8 RT (alternatives broken or CPU-bound). The top
    PT compute shaders (`7bbcc3d56fa7bc6c`, `4a76ec92b1acd9b4`, inline ray queries, 24k/17k SPIR-V lines) show no obvious
    Beer-added overhead (scalar function variables, a few small arrays, one memory-model qualifier).
  - **Resolved against a Windows reference (same card, YouTube benchmark: 1440p, DLSS Quality, PT, max, FG off: 60+
    indoors, 55+ outdoors):** Beer at the same settings, FG off: **56-59 indoors** (DLSS Balanced: 70). Indoors is within
    a few percent of Windows. Outdoors (the streaming area used all along): ~45 under Beer; no Windows number exists for
    that exact area, and PT cost rises sharply outdoors, so it is not a confirmed gap. The earlier "~1.6x" came from
    comparing against a 120-with-FG figure from a different scene. Note: the manager's RE9 settings were DLSS Balanced
    (render 1485x835), not Quality.
  - Still to confirm: FG 2x indoors should show ~110-120; the video's own outdoor spot for an outdoor comparison.
- **RE9 out-of-memory crash: per-thread block leak (fixed 2026-11-28).** RAM grew ~0.5 GB/min until the OOM killer
  ended the game (8.1-8.4 GB anon, 350 MB page tables, ~47k mappings; Proton reference ~10 GB total system RAM).
  Found with `BEER_MEM_PROF=1` (new: [MEM] line every 10 s: mappings, VirtualAlloc reservations, thread blocks, RSS
  split, Beer malloc, guest heap, D3D12 heaps, NVIDIA mappings) and an LD_PRELOAD mmap tracer
  (`/mnt/hdd2/beer-tools/mmaptrace/`): VirtualAlloc reservations stayed flat (~1,500) while 1-4 MB anonymous
  mappings created by the loader itself piled up. Cause: `alloc_teb_for_thread` maps a host call stack (1 MB), a
  signal stack (256 KB), the TEB, the implicit-TLS array and the EXE TLS data for every thread and never released
  them; `QueueUserWorkItem` starts a host thread per work item, and RE9 queues ~200 per second. Fix: per-thread blocks
  return to a pool at thread exit (pthread key destructor; DLL TLS blocks freed, TLS array removed from
  `g_tls_arrays`) and are reused after a 2 s quarantine. Result: mappings ~3,900 flat, page tables 34 MB, RSS ~5.9 GB
  flat, swap 0, 7,538 blocks reused 77k times in 6 min. `BEER_THREAD_BLOCK_POOL=0` restores the old behaviour.
  Follow-up: a real worker pool for QueueUserWorkItem (200 thread creations/s cost CPU and DLL_THREAD_ATTACH calls).
- **Launch note:** games started from a terminal share its systemd scope; an OOM kill then stops the terminal too
  (it took a Claude session down). `manager_launch.py` now runs the game in its own scope (`MEMCAP_GB`, default 11).
- **RE9 random GPU hang (open):** caught by the new GPU watchdog (default on; `BEER_GPU_WATCHDOG=0` off): the compute
  lane stopped with 49 submissions pending, direct lane waiting on it, Xid 109 CTX SWITCH TIMEOUT. Same shape as the
  2026-11-12 note (compute shader looping on bounds read from a buffer): likely a missing cross-queue dependency.
  Next: catch it with `BEER_VK_CHECKPOINTS=1` to name the shader.
- **RE9 path-tracing grain on hair, rain and smoke (2026-11-28): most likely the NVIDIA 610 driver, not Beer.**
  Symptom: with PT (+ Ray Reconstruction) grain on hair strands, rain and smoke, visible even in a still frame, at DLSS
  Quality and DLAA; RT High (no RR) clean; Windows clean. Ruled out by direct test: RR disocclusion mask
  (`BEER_NGX_NO_DISOCCLUSION=1`), frozen noise (frame-to-frame high-frequency correlation 0.09; hair 0.31 vs buildings
  0.27 = real detail), jitter/frame counter (normal Halton sequence), dropped passes (0 `[BD12 DROP]`, no failed PSOs),
  RR model (game ships DLSS 310.3; forced preset E via new `BEER_NGX_RR_PRESET=<n>`: same), RR created once with
  intact history, BLAS geometry/instance flags (identical bits, passed through), CUDA input views
  (`BEER_CUDA_DIAGNOSTICS=1`: handles, formats, depth-only aspect, layouts all correct), IEEE float controls
  (`BEER_SPV_FLOAT_CONTROLS=1`: same), aliasing discard (new `BEER_BD12_ALIAS_DISCARD=0`, vkd3d-proton behaviour:
  same, no new issues). RE9 passes RR no particle mask / transparency layer (game choice, same on all platforms).
  Timeline: game files unchanged since 2026-04-09; NVIDIA 595.84 (open) -> 610.57.04 on 2026-09-24; Proton looked
  right in July and now shows the same grain. Both Beer and Proton run RR's kernels through the driver's VK_NVX CUDA
  interop, so a 610 regression there fits. Not confirmed (driver downgrade not tested at the user's request; Proton
  also updated since July). Test if wanted: nvidia-driver-595-open 595.84, same spot.
  Tools: `BEER_NGX_DUMP=<trigger>` + `BEER_BD12_CAPTURE_DIR` (depth now skipped unless `BEER_NGX_DUMP_DEPTH=1`: its
  capture caused an Xid 31 copy-engine fault), `BEER_NGX_DIAGNOSTICS=1`.
- **Slow frames are heavy GPU frames (re9-mq24):** in frames > 30 ms the presenting thread uses ~6 ms CPU and waits ~31 ms,
  mostly on `0x60000252`/`0x60000221`; the fence it waits for reached the GPU 2.6 ms after the wait and the GPU then took
  23.5 ms (median; `0x252` GPU time median 9.8, p90 26 ms). Not a Beer lock, hold or CPU stall.
- **Per-frame GPU profile (re9-gpuprof27, `BEER_BD12_GPU_PROF=1 BEER_BD12_GPU_PROF_FRAME=20`):** the per-frame breakdown
  used to cap at 48 distinct operations and lump the rest as `other ffffffffffffff` (21-43 ms of each slow frame in
  re9-gpuprof26); now 512 tags, 8 printed, lump shown as `rest`. Window shares: AS builds 13.1%, dispatch 12.9%, CUDA
  (DLSS/RR) 11.6%, indirect dispatch 6.2%, draws < 1.5%. In slow frames: dispatch `bcc3d56fa7bc6c` ~5.8 ms, indirect
  dispatch `76ec92b1acd9b4` ~3.7 ms, and bursts of 40-80+ single-geometry BLAS full builds (`as-build 200001`, 3-11 ms).
  Caveat: the profiler's per-operation ALL_COMMANDS timestamps serialise the GPU, so small overlapping builds look more
  expensive than they are and absolute frame times are inflated (median "GPU frame" 22 ms here). Builds already run
  without Beer drains (`BEER_BD12_AS_BARRIERS`); one `vkCmdBuildAccelerationStructuresKHR` per build. Candidates: batch
  consecutive builds into one call (vkd3d-proton does), check whether `bcc3d56fa7bc6c` is slow because of translation.
- Process note: run 25 crashed because run 24 had not exited yet (two games, VRAM budget 1653 MiB). Check for a running
  `./loader` before each launch.
- **Status:** no behaviour change yet; all added tracing is gated by `BEER_FENCE_LATENCY` / `BEER_BD12_HITCH_SYSCALL`.

## Load time (Onimusha, warm page cache, NVMe)

- **Not disk I/O.** The game is on NVMe; ~360 MB actually came from disk in the first 66 s. `rchar` (all read() bytes incl.
  pipes) reached 24 GB: the decoded-video pipes (12 MB per 4K NV12 frame), not file streaming.
- **CPU-bound:** ~5.7 cores average over the first 66 s (user 153 s + sys 58 s: 28% kernel time). Sample split during load:
  libc/kernel 42%, guest code 41%, NVIDIA driver 10%, loader 6%.
- **ffmpeg was the biggest avoidable consumer** (see fixes 4-7). Per-reader decoder CPU and RAM came from clips the game
  opened but did not play.
- **Syscall counts, 45 s of load (strace -c):** futex 3.86M calls (619k EAGAIN), newfstatat 205k (100k failing), openat 91k
  (60k failing), getdents64 38k, readlink 36k (35k failing, `realpath()` of the same four parent directories ~4000 times),
  wait4 4.1k (ECHILD), getpid 26k. The failing opens/stats are the engine probing loose files under `natives/STM/...`.
- **Loader function costs during load:** `resolve_windows_host_path` 3.9% of samples (every non-exact path scans the directory),
  multi-object wait 3.1% + notify 2.3%, `Sleep` 1.0%, `bd12_pipelib_find` 0.6%, `fnv` 0.6%, `beer_virtual_free` 0.6%.
- **Load duration varies by +/-10 s run to run on its own.** BD12 `pso=` activity shows bursts (~8 s each) separated by idle
  gaps; across five runs of the same build (eager and lazy decoders alike) the second burst started at 24-54 s. Compare
  load changes over several runs, not one.
- **What is left in the load is the game's own work:** per-thread, ten worker threads at 55-77% of a core in guest code.
  Loader-side: ~3.6M futex calls in 45 s (wait/notify, critical sections) and ~1 core of kernel time. Candidates: spin
  briefly before sleeping in the multi-object wait and critical sections; cache `build_guest_dll_path` (4,000 `realpath` calls
  = 36k `readlink`s in 45 s, ~1% of CPU).
- strace -c needs a quiet machine and wall-clock `-w`; under strace everything is slower, so use counts, not times.

## First-run stutter: is caching the right approach? (2026-12-02, design note, not measured)

Symptom: after the initial load, frame times mostly settle, but the first run through content is very bad (frame-time
graph all red). Pipeline and shader caches only help the *second* run, so on their own they are an incomplete answer.

What a new pipeline costs the first time:
1. DXBC/DXIL -> SPIR-V translation on the CPU.
2. Driver compile in `vkCreate*Pipelines` (usually the largest part).
3. Anything that waits on 1 and 2.

Caches (translation cache, `VkPipelineCache`, RT pipeline cache) remove 1 and 2 on later runs only.

Options that help the first run:
- **`VK_EXT_graphics_pipeline_library`** (what vkd3d-proton and DXVK use): compile vertex-input / pre-raster / fragment /
  output parts separately and fast-link them, then optimise in the background. NVIDIA supports it. Check whether BD12
  uses it; if not, this is the largest known gap.
- **Never block the render or game thread on compile.** D3D12 expects a PSO to be ready at creation, and engines such as
  UE5 create them on worker threads during load, which hides the cost only if translation and compile run in parallel.
  A global lock or compile on the calling thread turns the same work into a hitch.
- **Shareable precompiled data**: the SPIR-V translation cache is driver-independent and could be shipped; the driver
  pipeline cache is per GPU and driver and cannot.
- **Skip the draw while its pipeline is not ready** (last resort: trades a hitch for a brief visual pop).

Do not assume pipelines are the cause. Other first-run costs that look the same on a frame graph: texture/buffer
streaming uploads, memory allocation and first-touch page faults, disk reads and decompression, and guest thread
contention. A correctness bug can also look like a performance one (PBZ: a 1x1 render area made Nanite draw nothing).

Next step: take one first-run scene and split frame time into translation, `vkCreate*Pipelines`, memory/upload work and
waiting (existing tools: `bd12_gpuprof`, shader-cache stats), then fix the biggest piece. Status: not yet measured.

## Open items / ideas (in priority order)

1. ~~Pipeline compile in steady state~~ (resolved: loading only; see findings). Loading itself takes ~40 s of compile at 1.5 ms per
   pipeline across ~17.7k creates: look at why 17.7k creates for 2.2k unique shader sets (distinct states, or repeated?).
2. ~58 full ALL_COMMANDS barriers and ~640 barriers per frame: reduce with per-resource tracking (correctness-sensitive).
3. Memory pressure: swap in use at 12.7 GB; review heap-guard size table (2^21 buckets), caches, ffmpeg buffering.
4. Sparse tile-mapping binds drain the lane once per mapping (see progress file, 2026-11-23).
5. GPU frame ~30% heavier than vkd3d-proton in an earlier comparison; root push costs ~10% GPU at the title screen.
6. `BEER_BD12_SAMPLE` startup crash on Onimusha.
7. `make test-media` does not link (pre-existing: missing vulkan_presenter symbols).
8. `VK_EXT_descriptor_heap` instead of `VK_EXT_descriptor_buffer` on NVIDIA: benched offline 2026-12-29, not worth porting now (at best ~1 fps in PBZ), see "2026-12-29 Descriptor heap bench".

## What -O2 does

`-O0` compiles every C statement literally: variables live in memory, nothing is inlined, no loop or register
optimisation. `-O2` turns on GCC's standard optimiser: values stay in registers, small functions are inlined, dead code
and repeated computations are removed, loops are tightened and instructions are scheduled. Typically 2-5x faster for
branchy code like the API shims, with no change in intended behaviour. The extra flags keep it conservative:
`-fno-strict-aliasing` (do not assume pointers of different types never overlap), `-fwrapv` (signed overflow wraps),
`-fno-delete-null-pointer-checks` (keep null checks), `-fno-omit-frame-pointer` (the unwinder and crash dumper walk frames).
The risk is code that only worked by accident at -O0 (uninitialised variables, undefined behaviour), which -O2 can expose.

## 2026-12-02 Phantom Blade Zero (UE5, RTX 4070 Ti SUPER, 1440p DLSS Quality)

- User-measured in gameplay: **57 fps RT off, 40 fps RT on**. GPU-bound (97% at 2685 MHz, ~180 W). Online references:
  RT costs ~20-22% vs raster (Wccftech); the same card does ~67-68 fps base at 1440p Very High **path tracing** DLSS
  Balanced (Gizbot); ~83 fps estimated at native 1440p Ultra without RT (CheckFPS). So Windows is likely 90+ fps RT off
  and ~70+ RT on at these settings: Beer is ~35-40% slower overall, and RT costs 30% here instead of ~20%.
- `BEER_BD12_GPU_PROF=1` in gameplay (RT on): AS builds looked like ~29% of GPU time (~150 BLAS refits/frame, ~48 us each)
  but that is the profiler's per-operation timestamps serialising builds the driver normally overlaps.
  `BEER_BD12_AS_FREEZE=1` (no refits at all) gains only ~4% (50 -> 52 fps in the same spot). Other top entries: one
  indirect compute shader 7f3f3244c4a20b dispatched ~65k times/s (~9%); the rest spread thin. CPU side small.
- AS build batching added (bd12_raytracing.c, like vkd3d-proton): consecutive builds are recorded as one
  vkCmdBuildAccelerationStructuresKHR, flushed by any other command-list method (LIST_CUR), list close, CUDA launches and
  scratch overlap. Batches average ~97 builds (largest 222). No measurable fps change (~50 either way); kept on as it
  matches vkd3d-proton. `BEER_BD12_AS_BATCH=0` disables.
- Conclusion: the gap is the general GPU overhead already seen in Onimusha (item 5 above), not RT-specific. Next step
  (deferred): per-pass GPU time comparison against the same scene under vkd3d-proton (descriptor binding / root push,
  barriers, translated shader cost).
- Related fixes this session: shader SPIR-V cache and in-memory VkPipelineCache bounded (PBZ RSS ~10-11 GB -> ~5.6 GB);
  persistent RT pipeline cache (PBZ RT boot probe needs < 500 ms per RT PSO).

### 2026-12-02 (evening) PBZ: where the GPU time is not

Same spot (bamboo bridge, the game boots straight into it), RT on, measured from `[BD12 PROF]` present counts.
Per frame at ~50 fps: 52 ExecuteCommandLists, ~222 vkQueueSubmit2 (one per list plus one per Signal, as vkd3d-proton),
~1050 barriers, ~320 full ALL_COMMANDS barriers, ~277 render passes, ~1850 indirect dispatches of one shader
(7f3f3244c4a20b), ~150 BLAS refits. GPU 97% busy but only ~155 W (card limit 285 W).

- **Aliasing barriers: not it.** `BEER_BD12_FULL_SITES=1` shows all ~320 full barriers per frame come from one site,
  the aliasing-barrier case in `cl_barrier` (UE's transient resources). `BEER_BD12_ALIAS_BARRIER=none`: 51 fps vs 51.
- **Root CBVs as pushed uniform buffers: no gain, left opt-in.** vkd3d-proton (state.c, bindless flags) avoids
  raw-address root CBVs on NVIDIA ("CBV's really require push descriptors on NVIDIA ... ~15% in some cases"); Beer's
  root-push path reads every root CBV through its address in the push block. Implemented the same thing:
  `BEER_BD12_CBV_PUSH=1` enables VK_KHR_push_descriptor + descriptorBufferPushDescriptors, adds a 32-binding
  push-descriptor set after the descriptor-buffer sets, translates root CBVs as UBOs there (layout hash changes) and
  pushes changed ones per draw/dispatch (`bd12_db_push_cbvs`). Clean measurement (dynamic resolution off, 400 s run,
  compiles finished, same spot): 50-51 fps vs 50.4 for the default run right after. Picture not compared in detail.
  The first two cold runs ended in the game's own TerminateProcess(0xFFFF7001) as world rendering began (cause not
  found; later runs did not).
- **Measurement traps found.** (1) With the game's dynamic resolution on, fps follows the game's target, not GPU
  cost (a 43 fps "baseline" during the evening was that setting). Check `bUseDynamicResolution=False` first.
  (2) The game does not boot into gameplay by itself; someone has to enter, and the title/loading screen reads as
  ~60 fps with ~4,500 render passes per window. (3) Anything that changes pipelines (`BEER_BD12_CBV_PUSH`,
  `BEER_VK_ROBUST`) makes the driver rebuild ~900 slow pipelines (3-19 s for the largest compute shaders), minutes of
  pop-in, and the next run rebuilds 673 of the same 700 again: runs ended by the scope's RuntimeMaxSec do not leave
  them in the driver cache. `BEER_VK_ROBUST=0` never left the loading screen in 330 s, so it is unmeasured
  (vkd3d-proton requires robustBufferAccess2/robustImageAccess2 as well, so parity is expected).
  (4) `BEER_DLSS_RATIO`, `gq.Ind.ResolutionQualityLevel` and `ResolutionSizeX/Y` do not change PBZ's render size
  (stays 1708x961); the resolution-scaling test needs the in-game menu.
- Cache volume is at 98% (translation cache 16 GB).
- Not yet tried: render resolution scaling (in-game DLSS mode) to split per-pixel cost from fixed per-frame cost, per-list GPU timestamps (the per-operation
  profiler serialises the GPU), the 1850 small indirect dispatches per frame.

### 2026-12-03 PBZ: the frame is mostly fixed cost (resolution test + per-list GPU timing)

- **Resolution scaling (user, in-game DLSS mode, same spot, RT on):** DLAA 2560x1440 30 fps (33.3 ms), Quality
  1708x961 50 fps (20.0 ms), Ultra Performance 853x480 63 fps (15.9 ms). Quality -> Ultra Performance removes 75% of
  the pixels and saves 4 ms; extrapolated to zero pixels ~14.5 ms remains. Windows renders the whole Quality frame
  in ~14 ms (70+ fps), so the gap is fixed per-frame cost, not per-pixel shader cost.
- **Not a saturated CPU thread** at Ultra Performance: GameThread 78%, RHIThread 63%, RenderThread 38% of a core.
  Present waits ~0.45 ms there (3.9 ms at Quality). GPU "96%" at ~150 W in every mode.
- **New `BEER_BD12_GPU_PROF=lists`** (bd12_gpuprof.c): two timestamps per command list (start without a stage, end
  after all its work) instead of one per operation, so the GPU is not serialised (fps 63 -> ~60 with it on). Reports
  the GPU time per kind of list and how long no list was in flight. At Ultra Performance, per frame (~12.9 ms of GPU
  clock, 119 frames per report): something in flight 87-88%, **nothing in flight ~12%** (~55 gaps per frame, ~29 us
  each, plus ~0.4 ms in gaps over 0.2 ms). List times (overlapping, they add up to 17.4 ms per frame): AS build list
  2.0 ms, the three lists of the ~1850 small indirect dispatches (7f3f3244c4a20b) 1.9 ms, compute list a276462fd3fb3d
  1.8 ms, ~107 lists per frame with only copies/clears/barriers 1.35 ms, DLSS 1.2 ms, largest draw lists 0.8-0.9 ms
  each. No single dominant list.
- **CPU side of the same frames** (`[BD12 PROF]`, per frame at 63 fps): descriptor copies ~3.3 ms (~3,150 calls,
  ~1.05 us each), vkQueueSubmit2 ~1.8 ms (~225), ExecuteCommandLists ~1.0 ms. With RT on every copy into a
  shader-visible heap also updates the heap mirror descriptor set (`bd12_heap_copied` -> `bd12_mirror_write` ->
  vkUpdateDescriptorSets plus liveness checks), which only the RT pipelines read. The ~12% of GPU time with nothing
  in flight says parts of the frame are fed by the RHI thread slower than the GPU consumes them.
- Leads, in order: (1) measure how much of the descriptor-copy time is the mirror (`BEER_PROF_SAMPLE`), then either
  flush dirty mirror ranges once per DispatchRays or move RT pipelines to the descriptor buffers and drop the mirror;
  (2) per-submit cost (~8 us x 225); (3) the 1850-dispatch lists and the AS list.
- The game's own TerminateProcess(0xFFFF7001) during loading/entry also happened on the default path (1 of ~10 default
  runs tonight), so it is not specific to `BEER_BD12_CBV_PUSH`. Cause unknown.
- **Heap mirror made lazy (bd12_mirror.c), opt-in `BEER_BD12_MIRROR_LAZY=1` (off by default since 2026-12-07).** Measured
  split first (`mirror-write=` in `[BD12 PROF]`): of 468 ms descriptor-copy time per 2 s window, 312 ms was
  `bd12_mirror_write` (~617k single-slot writes, each under two locks with its own vkUpdateDescriptorSets). Now a
  write only marks its slot in a bitmap and `bd12_mirror_prepare` (every draw/dispatch that binds the mirror: DXR
  dispatches, per-draw bindless pipelines) writes the marked slots in runs. Result at the same spot, Ultra
  Performance: descriptor-copy 468 -> 193 ms, mirror 312 -> 111 ms (130 flushes, ~240k slots) per window, i.e.
  ~1.35 ms less RHI-thread time per frame; picture correct (screenshot). **fps unchanged (62 vs 61-63)**; the
  present wait grew by about the same amount, so the frame is GPU-limited and the ~12% "nothing in flight" is not
  the CPU feeding too slowly. The fixed ~14.5 ms is GPU work.
- Always-on diagnostic for the intermittent self-exit: a TerminateProcess(self, nonzero) now prints `[SELF-EXIT]`
  (deciding thread, seconds since start, a 64-deep chain, and for every thread its state, CPU ticks, blocking
  syscall and pc).

### 2026-12-06 PBZ: two leads ruled out (indirect count, UAV coherence scope)

- **ExecuteIndirect dispatch with a count buffer: not used by PBZ.** `cl_execute_indirect` ignores the count buffer for
  dispatch signatures (loops `max_count`), which looked like a source of the ~1850 indirect dispatches per frame.
  `BEER_BD12_INDIRECT_LOG=1` (now also covering dispatch signatures) and the `[BD12 DROP]` counter showed zero
  count-buffer ExecuteIndirect calls in gameplay: those dispatches are the game's own single indirect dispatches.
- **dxil-spirv coherence-scope patch: no cost.** Beer's patch in `third_party/dxil-spirv/dxil_converter.cpp` makes
  coherence inferred from group barriers device-scope (upstream: workgroup), which on NVIDIA could bypass L1.
  New opt-in `BEER_DXIL_UAV_SCOPE=workgroup` restores upstream (part of the translation-cache key). Same standing
  spot, RT on, no compiles running: workgroup 57.1 fps, default 59.0 fps (noise). Driver statistics for the two hot
  compute shaders are identical in both modes. Almost no pipelines recompiled with the switch, so few PBZ shaders
  are affected at all.
- **New diagnostic `BEER_BD12_PIPE_STATS=all|<hash>,...`** (bd12_cmd.c, VK_KHR_pipeline_executable_properties):
  `[PIPESTATS]` lines with the NVIDIA register count, binary size and shared memory per pipeline. Hashes match on their
  low 56 bits, as `BEER_BD12_GPU_PROF` prints them. Only listed pipelines get the capture flag (it changes their
  driver-cache key). PBZ: 7f3f3244c4a20b (the ~1850-dispatch shader) 128 registers, 9984 B shared memory;
  a276462fd3fb3d 72 registers, 3072 B shared memory.
- **Measurement trap:** running `./loader` directly skips the manager's `shader_cache_dir` (`BEER_CACHE_DIR`), so a run
  uses an empty `~/.cache/beer` and recompiles everything (pop-in, wrong picture for minutes). Pass
  `BEER_CACHE_DIR=<manager shader_cache_dir>` for measurements.
- Beer's DXIL path is dxil-spirv itself (the vkd3d-proton translator), so the core translation is shared. What remains
  to compare is the binding model and the options passed. Next: a vkd3d-proton (Proton) run at the same spot for a
  Linux ground truth.

### 2026-12-06 PBZ: submission batching (+6.6%)

- **Submit mix** (new `queue-ops(...)` counter in `[BD12 PROF]`), per frame: 52 ExecuteCommandLists, each followed
  directly by a Signal; 102 Signals in total; 71 Waits. Each operation was its own vkQueueSubmit2: ~225 per frame.
  PBZ uses 3 Vulkan queues (direct 0, async compute 1, copy 2), so the Waits are real cross-queue syncs.
  `BEER_BD12_GPU_PROF=lists`: nothing in flight on any queue for 14-15% of GPU time (~2.1 ms per frame, ~65 gaps).
- **Submission batching** (bd12_com.c `queue_batch_*`): a Wait is kept for the next Execute on its queue, an
  Execute for the next operation on its queue, and Wait + Execute + Signal go out as one submission. A Signal is
  never kept (it sends what is pending at once), so fences become visible exactly as before; kept lists can only be
  awaited through a later Signal. Present, tile mappings (sparse binds) and queue destruction send pending work first.
- **Result** (same standing spot, RT on, both runs with `GPU_PROF=lists`, so ~5% below unprofiled fps): submits
  24.5k -> 11.6k per 2 s window (~225 -> ~100 per frame), ExecuteCommandLists CPU time 180 -> 33 ms per window,
  GPU in flight 86% -> 90%, **54.5 -> 58.1 fps (+6.6%)**. No visual problems or hangs in ~3 minutes of play.
- **Default on** (2026-12-06); `BEER_BD12_SUBMIT_BATCH=0` restores one submission per operation. Watch RE8/RE9/Onimusha
  (multi-queue, sparse binds) for ordering problems.
- Remaining idle ~10%: still ~7,100 gaps per window, so most handoffs remain; the leftover cost is the cross-queue
  semaphore latency itself.

## 2026-12-07 RE8 in-game: where the 150 vs 180 fps gap is not

Same in-game spot each run (user), RTX 4070 Ti SUPER, image quality 1.0. Baseline 149.2 fps (median of 40 reports).
- **Not idle time or CPU:** `BEER_BD12_GPU_PROF=lists`: GPU in flight 97%, ~2.7% gaps; Beer's submit CPU time ~27 ms/s.
  Per frame: main draw list ~5.1 ms, second draw list ~0.8 ms, AS builds + their compute ~0.55 ms.
- **Resolution (user):** image quality 0.5 gives 230 fps, GPU still 100%: ~2.3 ms of the 6.67 ms frame scales with
  pixels, ~3.6 ms (if 0.5 is per axis) is fixed GPU work. No Windows number at 0.5 to split the gap.
- **Per shader (`BEER_BD12_GPU_PROF=1`):** cost spread over hundreds of operations, nothing dominant: top compute passes
  0.18-0.32 ms each, ~156 tiny dispatches per frame of each of two shaders (~3 us), five full-screen copies (game's own).
- **Translator is not the difference:** the six top compute shaders through BSC (`BEER_BSC_ONLY`) run within 1% of
  dxil-spirv (one +7%). Decompiled code is clean.
- **NaN-aware min/max/clamp:** `BEER_SPV_FMINMAX=1` (new diagnostic, bd12_translate.c) rewrote ~278k NMin/NMax/NClamp
  to FMin/FMax/FClamp: 145.9 fps, no gain.
- **Barriers (~124 per frame, no full drains):** `BEER_BD12_BARRIER_TEST` (new diagnostic, bd12_device.c / bd12_com_list.c):
  1 = drop memory and buffer barriers: GPU hang (Xid 109) while loading the level (they carry real dependencies);
  3 = drop UAV barriers only (~10 per frame): 142.4 fps, no gain; 4 = image transitions do not wait: 148.5, no gain.
  Barriers are not the gap.
- Left: the binding model (descriptor-buffer lookups for every texture/buffer/constant access vs NVIDIA's native
  D3D12 binding), and per-operation GPU cost of draws/dispatches.
- **Reference: Proton (vkd3d-proton) 165 fps at the same spot** (user), and it loads much faster. So ~10% of the gap is
  Beer-specific. vkd3d-proton's SPIR-V for the same shaders was dumped (`VKD3D_SHADER_DUMP_PATH`, cache off;
  /mnt/hdd2/beer-trace/vkd3d-dump; its .dxil files match Beer's FNV-1a hashes) and diffed against Beer's:
  - vkd3d-proton translates min precision as native 16-bit: `BEER_DXIL_MIN16_NATIVE=1` (new, opt-in, part of the
    cache key) does the same: 148.0 fps, no gain (Ada runs fp16 at the fp32 rate).
  - vkd3d-proton uses VK_NV_raw_access_chains. Beer's `BEER_VK_RAW_ACCESS_CHAINS=1` rendered garbage and hung: dxil-spirv's
    raw chains do not add the SSBO offset-buffer remainder, and Beer aligned SSBO descriptor bases down to 16. With raw
    chains on (NVIDIA) Beer now aligns them to 4 (exact view starts, as vkd3d-proton effectively does): picture correct,
    148.1 fps, no gain. Still opt-in.
  - Root CBVs: vkd3d-proton reads them as uniform buffers; Beer's `BEER_BD12_CBV_PUSH=1` (same model) gave no gain earlier.
  So the shader code is not where Beer and vkd3d-proton differ in speed. Next: pipeline/command-level differences, and
  load time.
- **All three vkd3d-like switches together** (raw chains + native min16 + CBV push): 145.3 fps, no gain.
- **GPU work per kind** (`BEER_BD12_GPU_PROF=1` now prints a `by kind` total line): per frame ~650 dispatches (~4.7 ms),
  ~1,060 draws (~3.1 ms), 5 game image copies (~0.48 ms), AS builds ~0.18 ms, clears/buffer copies negligible. Every top
  operation is a game shader; no Beer-internal GPU work of note.
- **Next (resume here):** count what Beer records around each dispatch/draw (pipeline binds, descriptor-buffer offset
  sets, push-constant updates, dynamic-rendering breaks) against vkd3d-proton's pattern; opt-in test without
  VK_PIPELINE_CREATE_DISPATCH_BASE_BIT on compute pipelines (bd12_cmd.c, never needed on the descriptor-buffer path);
  load time (Proton loads RE8 much faster).

## 2026-12-07 PBZ: redundant compute binds (no gain) and the 0xFFFF7001 exit explained

- **One-frame command trace** (`BEER_BD12_TRACE_FILE`, now also logging every ResourceBarrier call with its
  contents): per frame ~2,730 ExecuteIndirect calls (2,350 dispatch, all `max=1`, no count buffer), 1,841 of them
  shader 7f3f3244c4a20b in long runs inside the same lists, **no barriers between them**; ~460 ResourceBarrier calls,
  mostly aliasing batches and transitions. So Beer adds no synchronisation around those dispatches.
- Beer re-bound the compute pipeline before every descriptor-buffer dispatch. Now skipped when the same pipeline is
  bound (`list->bound_compute`, reset by any internal dispatch, CUDA launch, new command buffer or non-descriptor-
  buffer bind). Opt-in: `BEER_BD12_SKIP_REBIND_CS=1`. Interleaved at the bridge (render 1263x710, RT on):
  old 58.5 / 58.3 fps, new 59.0 fps: **no measurable gain**. Left opt-in.
- **Pipeline compiles are not a cache bug.** Every run builds ~3,000 pipelines (~250 s of compile time across threads),
  but no slow pipeline repeated across today's six runs: each run meets new variants, the driver cache keeps them
  (its index is written even when RuntimeMaxSec ends the run).
- **The intermittent exit 0xFFFF7001 is the game's crash reporter.** Disassembly of the caller (PBZ.exe 0x1491f97f1)
  and its strings: crashpad's `UnhandledExceptionHandler` signals the crash server, waits 60 s, then
  "crash server did not respond, self-terminating" with 0xFFFF7001. The dump shows the decision on **RHIThread**:
  an exception nobody handled on the RHI thread, about a minute before the exit, around the first frames of world
  rendering. Beer did not log it: exceptions handed to the top-level filter were silent unless
  `BEER_EXCEPTION_DIAGNOSTICS`. Now always logged (`[UNHANDLED]`: code, address as module+offset, parameters,
  thread, registers, a 64-deep chain from the faulting stack), at most 8 per run. Next occurrence gives the fault.
- **Image creation for compression, opt-in `BEER_BD12_IMAGE_FORMATS=1`** (bd12_image.c): every Beer image was
  MUTABLE_FORMAT with no format list, depth included (depth views always use the image's own format, so the flag
  is useless there). The switch drops it for depth/stencil and gives colour images a VkImageFormatListCreateInfo
  of their DXGI family (vkd3d-proton does the equivalent); views outside the list are logged (none in PBZ). No
  pipeline changes, so no recompiles. Bridge, render 1263x710, RT on: on 57 / 57.4 / 59.5 fps, default 56 (and 58-59
  in today's earlier default runs): **within noise, at most a few percent**. Picture correct. Left opt-in.
- **Clocks and link are not it:** during gameplay 2700 MHz core, 10501 MHz memory (the card's maximum), PCIe Gen4 x16.
  Still ~151 W at 96-97% "utilisation" (card limit 285 W): the GPU is occupied but its units are mostly waiting.

## 2026-12-08 RE8: power draw matches Proton; depth-bounds test added (no gain)

- **Power at the in-game spot:** Proton (165 fps) ~246 W, 99% busy, memory controller 44%; Beer ~250 W, 99%, 45%. So RE8
  under Beer is not stalled (unlike PBZ at ~151 W): the GPU is fully loaded and does ~10% more work per frame than under
  Proton.
- **Capability answers compared with vkd3d-proton** for what RE8 queries (OPTIONS, 1, 2, 3, 4, 5, 6): Beer said no where
  vkd3d-proton says yes for DepthBoundsTestSupported, ROVsSupported, ConservativeRasterizationTier,
  VPAndRTArrayIndexFromAnyShader..., ViewInstancingTier, WriteBufferImmediate. VRS is answered tier 2.
- **Depth-bounds test implemented, opt-in `BEER_BD12_DEPTH_BOUNDS=1`** (bd12_pso.c DEPTH_STENCIL1 flag, bd12_graphics.c
  pipeline state + dynamic bounds, List1::OMSetDepthBounds was a no-op, OPTIONS2 answer). RE8 uses it as soon as it is
  offered (`[BD12] pipeline with the depth-bounds test created`, `OMSetDepthBounds in use`). Picture correct (user).
  Same spot, both runs with `BEER_BD12_PROF=1`: on ~140 fps (user moved during parts of it), off 142 fps: **no gain**.
  49 render passes and ~125 barriers per frame either way.
- DEPTH_STENCIL2 / RASTERIZER1 / RASTERIZER2 pipeline subobjects (types 26-28) are still stepped over unread.
- Next: per-frame draw / dispatch / render-pass counts under Proton at the same spot against Beer's (~1,060 draws,
  ~650 dispatches, 49 passes), to tell "different frame" from "same frame, dearer operations".

## 2026-12-09 RE8: same frame under Beer and Proton (vkcount layer); bounds checks cost little

- **New tool: `vkcount` Vulkan layer** (/mnt/hdd2/beer-tools/vkcount, installed as
  ~/.local/share/vulkan/explicit_layer.d/VkLayer_BEER_vkcount.json + ~/.local/lib/libvkcount.so). Counts recorded
  commands per presented frame, identically under Beer and Proton. Enable with
  `VK_INSTANCE_LAYERS=VK_LAYER_BEER_vkcount` (Steam launch option: `VK_INSTANCE_LAYERS=VK_LAYER_BEER_vkcount %command%`);
  output `$BEER_VKCOUNT_OUT` or `~/.cache/vkcount-<pid>.log`, one line of per-frame averages every 2 s.
- **In-game medians, Beer / Proton** (layer on; fps 147 / 157): draws 193+869 indirect / 198+912; indices 122k / 148k;
  dispatches 652 / 683; dispatch groups 660k / 874k; render passes 49.6 / 47.6; pass pixels 167M / 164M; image copies
  34.8M / 35.5M pixels; barrier calls 135 / 96 (image barriers 236 / 235); compute pipeline binds 657 / 90; image
  clears outside passes 3 / 0; push descriptors 0 / 577; push constants 1,719 / 2,583; submits 7 / 7.
  The game draws the same frame under both (Proton's slightly heavier, possibly a different standing position), so the
  gap is cost per operation, not a different path chosen from Beer's capability answers.
- **The spot is not reproduced exactly between runs:** dispatches per frame were 652 (baseline run), 739
  (`BEER_VK_ROBUST=0` run), 683 (Proton). Small fps deltas between runs are within that. The dispatch count works as a
  fingerprint of the spot; compare runs only when it matches.
- **`BEER_VK_ROBUST=0` on RE8** (first time it loaded and ran): 150.7 fps steady at 739 dispatches vs 147.3 at 652:
  **+2% at most**, picture not checked in detail. vkd3d-proton requires the same robustness features, so this is not a
  Beer-vs-Proton difference either.
- Untested on RE8: `BEER_BD12_SKIP_REBIND_CS=1` (657 vs 90 compute binds), the two extra render passes and three
  out-of-pass image clears per frame.
- **Repeatable view (load the save, controls untouched): 651 dispatches per frame in both runs.** Baseline 148.0 fps;
  `BEER_BD12_SKIP_REBIND_CS=1` (compute binds 657 -> 77 per frame) 145.6-148 fps: **no gain**. Both runs show
  stretches at ~140 fps with the same counts (cause not looked at).
- `BEER_BD12_IMAGE_FORMATS=1` on RE8, same view (651 dispatches): 147.6 fps vs 148.0 baseline: **no gain**, no views
  outside the format lists.
- Still open for RE8: a Proton number at this exact view (save loaded, controls untouched) to size Beer's own share of
  the gap; the two extra render passes and three out-of-pass image clears per frame.
- **Proton from the same save, controls untouched** (~/.cache/vkcount-201262.log): the view matches Beer's (draws
  192 / 192, indices 124k / 122k, indirect draws 881 / 869), yet Proton records 668 dispatches and 874k dispatch
  groups against Beer's 652 and 660k. So the extra ~214k groups are vkd3d-proton's own work (likely its compute-shader
  clears: Beer does 3 vkCmdClear*Image per frame, Proton none), not the game's. Only two clean fps samples (161.8,
  158.8; the game sat at 1 fps for most of the run, probably unfocused), so Proton is roughly 160 here against
  Beer's 148 with the layer loaded: Beer's own share is about 7%.
- Next: extend vkcount to put GPU timestamps around each render pass and each run of dispatches, so the same tool
  gives per-pass GPU time under Beer and Proton and the pass where Beer loses its ~0.5 ms shows directly.

## 2026-12-09 Presentation path: XWayland vs native Wayland (test cube, not a game)

- Setup: GNOME Shell 50.1 (Wayland session), NVIDIA 610.57.04, 2560x1440 @ 180 Hz. Beer presents through an X11
  surface on XWayland (`[VULKAN] XWayland swapchain presenter`), present mode IMMEDIATE, plus one vkCmdBlitImage per
  frame into the swapchain image; the log also shows `swapchain suboptimal at present: kept`.
- vkcube windowed 2560x1440, vkcount layer for fps: XWayland IMMEDIATE ~5,300 fps (0.19 ms per frame; Xwayland
  process 20-25% GPU, gnome-shell 6-15% in nvidia-smi pmon); native Wayland MAILBOX ~16,500 fps (0.06 ms per frame,
  Xwayland idle). Native Wayland offers no IMMEDIATE here and XWayland no MAILBOX, so the modes differ: mailbox drops
  frames before the compositor, so the ~0.13 ms per frame difference is an upper bound for the XWayland cost.
- At RE8's 148 fps (6.76 ms) that bound is ~2%. Not measured in a game: a fullscreen window may already take
  Xwayland's flip path (no copy). Next game run: record `nvidia-smi pmon` for Xwayland / gnome-shell during gameplay.

## 2026-12-09 (evening) RE8: what a tiny dispatch really costs; profiler `runs` mode; corrected ranking

- **`BEER_BD12_SKIP_CS` on the five tiny buffer shaders (fe8bf9b48baee646, e052cfdfb90ad7d0, 283d10379a895ac9,
  1f7fec65c691b6ea, e6841736885adb0e) hangs the GPU while loading** (Xid 109, CTX SWITCH TIMEOUT, then a SIGSEGV in the
  driver from record_zero_fill). Later shaders loop on what they write. Do not drop them to size their cost.
- **Standalone benchmark `/mnt/hdd2/beer-tools/dispbench`** (2,000 dispatches of a 256-thread bindless buffer copy in
  one command buffer, GPU timestamps around the batch): 100 ns per dispatch; the same with a pipeline rebind, 16- or
  128-byte push constants, or alternating two pipelines before each; **893 ns with a buffer barrier between
  dispatches**. So Beer's per-dispatch setup is free on the GPU, RE8's ~550 tiny dispatches cost ~0.06 ms per frame,
  and the per-operation profiler (`BEER_BD12_GPU_PROF=1`) overstates every small operation by ~2 us.
- **New `BEER_BD12_GPU_PROF=runs`** (bd12_gpuprof.c): one timestamp per run (all consecutive draws of a render pass,
  tagged with the first draw's pipeline; consecutive dispatches of one shader; everything else alone). RE8 at the
  repeatable view runs at ~140 fps with it (148 unprofiled, 124 with per-operation timestamps).
- **RE8 ranking in runs mode, per frame (7.05 ms measured):** 5 image copies 0.47 ms; compute 38eae42a3b43f2 0.45;
  draw run 9b2bb254078eda (185 draws) 0.44; full-screen draw 6e5ebc4c038a3a 0.43; draw run 955f7cb96fb5ed (115) 0.33;
  draw run 3519c8d0963dfc (260) 0.28; compute 1ee10add7210bb 0.26; compute 8efdc04ad574b4 0.24; draw run
  ab6bf739d8659c (201) 0.22; then ~30 entries of 0.05-0.19 ms. The five tiny shaders together: ~0.3 ms (still one
  timestamp each where they alternate). Nothing above 7% of the frame.
- **Presentation:** during RE8 gameplay Xwayland shows no GPU use in `nvidia-smi pmon` (fullscreen flip path, no
  copy); gnome-shell 7-8% in 5 of 20 samples, none in the rest.
- **RE8 settings note:** Image Quality is 1.3 (user: same on Windows), so in-game targets are 3328x1871 at a
  2560x1440 output.
- **RE8's per-frame image copies** (`BEER_BD12_COPY_SUMMARY=1`, new: prints each distinct copy at first and 1000th
  use): one colour copy (B10G11R11, 3328x1871) and two CopyResource of the D32_S8 depth-stencil buffer (3328x1871) to
  two different destinations. cl_copy_resource issued each depth-stencil copy as two vkCmdCopyImage, one per plane.
- **Fix, opt-in `BEER_BD12_DS_COPY_MERGE=1`** (bd12_com_list.c cl_copy_resource, bd12_image.c
  bd12_cmd_copy_image_depth_stencil): depth and stencil of each mip/layer in one vkCmdCopyImage (aspect DEPTH|STENCIL)
  when source and destination have the same format and sample count. Same view, `GPU_PROF=runs`: copies 5 -> 3 per
  frame, copy time 0.47 -> 0.23 ms per frame, **140 -> 147 fps with the profiler on (+0.24 ms per frame)**.
  Unprofiled fps and a picture check are pending. CopyTextureRegion is unchanged (the game names one plane there).
- **Constant-buffer loads inside loops: not a lead for RE8.** New harness `/mnt/hdd2/beer-tools/dispbench/shbench`
  (one 3328x1871 compute dispatch of a test shader, GPU timestamps; `loop.comp` variants). 18 BDA constant-buffer
  row loads inside an 8-iteration loop: 0.71 ms; hoisted in front of the loop: 0.76 ms (slightly worse). Only when
  the loop also stores to a buffer does the driver stop hoisting by itself (1.16 ms in-loop vs 0.80 ms hoisted).
  RE8's 0638eae42a3b43f2 (18 row loads in its loop) and d91ee10add7210bb have no buffer/image stores inside their
  loops (only Function variables), so hoisting in the translator would not help them. robustBufferAccess made no
  difference to any variant. Worth remembering for shaders that write UAV buffers inside loops.
- The `/mnt/hdd2/beer-trace/re8sh2` corpus SPIR-V is dxil-spirv output (generator 30017); BSC's generator word is
  0x42455200.
- **BSC vs dxil-spirv per shader, in-game** (`GPU_PROF=runs`, same view, both with DS copy merge): non-draw GPU time
  3.42 vs 3.44 ms per frame, draws 2.45 vs 2.61, 294 vs 289 presents per 2 s. The big compute shaders are equal
  (38eae42a3b43f2 0.40 -> 0.38/0.33, 1ee10add7210bb 0.265 -> 0.264, 8efdc04ad574b4 0.222 -> 0.223). Three looked
  slower under BSC (8c016113a0bdcd +0.09, 2f4477f960d31c +0.07, 7cad8aebb74bbf +0.03) and 7fa10182e0ba76 faster
  (-0.04). Graphics pipeline hashes differ between translators, so draws only pair up by rank.
- **BSC now decorates write-only storage images NonReadable** (bsc_emit.c heap_mark / scan_image_reads /
  decorate_image_access; `BEER_BSC_UAV_ACCESS=0` turns it off; in the cache key). dxil-spirv does this per resource;
  BSC per shared variable (one reader keeps it readable). Corpus: 6010/6010 valid; no decorated image is read (checked
  on 3000 shaders). In-game it moved the three shaders very little (0.251 -> 0.231, 0.166 -> 0.161, 0.086 -> 0.073).
- **Offline check of a real shader: `/mnt/hdd2/beer-tools/dispbench/re8bench`** (mutable-descriptor set, push words as
  RE8's 2a8c016113a0bdcd expects, 3328x1871): dxil-spirv output 0.049-0.052 ms, BSC output 0.050-0.052 ms.
  Identical, although the SPIR-V differs (signed vs unsigned coordinates, 16-bit vs masked 32-bit Morton math,
  phi vs Function variable, NonPrivateTexel). So the in-game per-shader differences of this size are attribution
  shifts between neighbouring work in the profiler, not codegen. Conclusion so far: on NVIDIA, SPIR-V-level
  differences of this kind are levelled by the driver's compiler; no translator-side time found on RE8 yet.
- **DS copy merge, unprofiled, back to back, warm caches, same view (651 dispatches):** off 143.1-144.7 fps, on
  147.0-148.9 fps (about +2.6%, ~0.18 ms per frame; the profiler showed the copy time go 0.47 -> 0.23 ms).
  Open point: the morning baseline for this view was 148.0 without the merge, and a run with the merge right after a
  rebuild (cold shader cache) gave 144.5. So either the baseline drifts ~4 fps between sessions or tonight's build
  lost ~4 fps elsewhere that the merge wins back. Next session: re-run off/on twice each, alternating, and if off
  stays at 144, bisect tonight's changes (gpuprof run mark in the render-pass path, copy summary block, depth bounds).
  Do not measure in the first run after a rebuild: the cache key includes the loader binary.
- **DS copy merge play test (RE8, user moving around, 2026-12-09 night):** nothing broken. Still opt-in until it has
  been seen in other games (Pragmata, PBZ, RE9).

## 2026-12-09 (night) PBZ reference numbers from the user

- Windows, same card, settings similar to the Beer runs: **about 70+ fps with ray tracing, 50+ fps with path tracing**
  (user's recollection, not a logged measurement). Beer: ~58 fps RT on at the standing spot (2026-12-06).
- Proton cannot be used as a reference for PBZ on this machine: it fails at start with a "Visual C++ not found or
  needs updating" error.
- **PBZ path tracing (user, 2026-12-10, from memory):** path tracing also hung at some point. Separate issue, not
  looked at yet; check before any path-tracing measurement.

## 2026-12-10 Windows reference screenshots (from the user)

Folder: `/mnt/FE5007855007443D/Users/MSI/Videos/NVIDIA/<game>/`, 2560x1440, overlay in the top-left corner
(D3D12 row: current fps, a low figure, and a third fps figure that reads like an average). GPU 98-99% busy in all of them.

| Game | Scene | fps now | third figure | GPU power | VRAM |
|---|---|---|---|---|---|
| RE8 Village | opening house, living room | 182 | 182 | 272 W | 6588 MB |
| RE4 | night forest path at the start | 103 | 108 | 270 W | 8281 MB |
| Pragmata | Level 4 hub room | 63 | 180 (not this scene) | 258 W | 10121 MB |
| Phantom Blade Zero, shot 22.25.01 | bamboo path | 60 | 57 | 216 W | 7512 MB |
| Phantom Blade Zero, shot 22.25.26 | bamboo path, a few steps on | 58 | 57 | 217 W | 7628 MB |

- PBZ (user, 2026-12-10): the 60 fps shot (22.25.01) is ray tracing and the 58 fps one (22.25.26) is path tracing. The user changed PBZ's
  settings to how they would play, which took Windows from ~70 to ~60; Beer has not been run with those settings yet
  and is expected to drop too.
- PBZ draws ~216 W at 98% busy where the RE games draw ~270 W.
- RE8: same scene and settings as Beer's 651-dispatch view (user confirmed). Windows 182 vs Beer 148 fps:
  5.49 vs 6.76 ms, so 1.27 ms per frame (19%) to find.

## 2026-12-10 (late) PBZ at the Windows spot: 29.5 fps vs 60

- Beer, bamboo path, the user's new settings, RT on, vkcount only (pbz-win-spot4): **29.5 fps average over 414 s**
  (27-31), GPU 90-91% busy at 144 W, RHIThread ~90% of a core. Windows screenshot at the same spot: 60 fps, 98%, 216 W.
  Per frame: ~1,000 draws, ~600 dispatches + **2,500 indirect dispatches**, 3,097 compute pipeline binds, 4,528 push
  constant calls, 1,178 barrier calls, 227 AS builds in 2 calls, 3 trace-rays, 101 submits.
- `GameUserSettings.ini` is the same on both sides apart from benchmark results and driver version
  (Windows 621.24, here 610.57). The game's own GPU benchmark result stored in it: Windows 871.7, Beer 885.5.
  DLSS ray reconstruction renders 1485x836 -> 2560x1440 here (log line `[NGX] CreateFeature 13`).
- `BEER_BD12_GPU_PROF=runs` at the spot (pbz-spot-prof.log, 26 fps with it on), per frame of ~39.4 ms measured:
  indirect dispatches 17.1 ms (7f3f3244c4a20b alone: 1,847 dispatches, 5.5 ms), dispatches 5.7 ms, AS builds 6.1 ms
  (218 BLAS, 4.5 ms; TLAS 0.7 ms), DLSS (cuda) 3.5 ms, draws 4.2 ms, buffer copies 1.5 ms, clears 1.1 ms.
- Open: this is below Beer's own earlier figures (2026-12-03: 50 fps at DLSS Quality, 30 at DLAA; 2026-12-06: 58 fps).
  Either the new settings cost Beer far more than Windows, or the current build regressed. Also not known: whether
  frame generation is on in the Windows figure (60 is exactly twice 30; the game calls Streamline's frame-generation
  setup here every frame and it fails).
- Memory: the first two launches after the loader rebuild peaked at 10.3 GB (+2 GB swap) while shaders compiled.
- **Tests at the spot the same night** (user confirmed the drop from the old settings is expected: dynamic resolution
  off, resolution scale 85% -> 100%, everything ultra; so 60 vs 29.5 is the gap to close):
  - `BEER_BD12_MQ_LANES=0,0` (all three D3D12 queue types on Vulkan queue 0): 31.6 fps while standing (30.9 average
    over 96 s). No change, so the cross-queue handoffs are not the cost, and the three queues give no overlap today.
  - `BEER_BD12_GPU_PROF=lists` (pbz-lists.log, ~30 fps with it), per frame of ~35 ms summed list time: the 7 lists
    with the 1,847 indirect dispatches of b67f3f3244c4a20b ("MainCS") 5.1 ms; ~110 lists with only copies/clears/
    barriers 3.7 ms; DLSS ray reconstruction 3.5 ms; MicropolyRasterize (c0a276462fd3fb3d, 2 lists) 3.2 ms; AS lists
    2.1 ms; TraceFromProbesCS (127697a222a8e135) 1.8 ms; 62a8f8378fc56bbd 1.8 ms; draw list 1b649656986bfd 1.75 ms.
    The list times add up to about the frame time, so little runs in parallel.
  - `BEER_BD12_IND_ARGS=1` + SIGUSR1 (pbz-indargs.log): of 640 sampled indirect dispatch arguments, **524 are
    0,1,1 (empty)** and 46 are 1,1,1. Most of the 2,500 indirect dispatches per frame do nothing.
  - `BEER_BD12_SKIP_CS=b67f3f3244c4a20b`: **32.9 fps** (63 s) against 29.5-30.9, i.e. 2-3 ms per frame for dispatches
    that are mostly empty. Picture not checked.
  - `/mnt/hdd2/beer-tools/dispbench/dispbench_ind` (new: indirect cases): 1,850 indirect dispatches cost 190-250 ns
    each on the GPU, also with zero groups, also with a pipeline rebind and 128-byte push constants before each. So
    the 1.1-1.6 us each costs in the game is not the indirect dispatch as such; the benchmark differs from the game in
    using descriptor sets (game: descriptor buffers) and a trivial shader (game: 128 registers, 9984 B shared memory).
  - Present: each Present waits for the previous frame's blit fence (vulkan_presenter.c); the 21 ms per frame spent
    there is the GPU finishing the previous frame, so the frame is GPU-limited, not RHI-thread-limited.
- Next: put the real shader and Beer's descriptor-buffer binding into dispbench_ind to find what makes an empty
  dispatch cost over 1 us here; then the ~110 small lists per frame.

## 2026-12-11 Dynamically indexed samplers cost ~2.4 us per dispatch on NVIDIA (found offline)

- **Reproduction** (`/mnt/hdd2/beer-tools/dispbench/hotbench <dispatches> <groups> <shader.spv>`, Beer's set layout:
  set 0 mutable heap, 1 sampler array, 3 offsets, 4 SSBO heap, 5 a sampler table as 32 single bindings): PBZ's
  b67f3f3244c4a20b costs **2.1-2.3 us of GPU time per dispatch even with zero groups**, direct or indirect, with or
  without rebinding or push constants; a trivial shader in the same layout costs 0.13-0.27 us.
- **Cause, from a scan of 150 random PBZ compute shaders** (two groups: ~0.1 us and 2-3 us; 103 slow, 47 fast): every
  slow one samples through the sampler heap. Minimal shaders (`samp*.comp`, 1,850 dispatches of 1 group):

  | Sampler binding | ns per dispatch |
  |---|---|
  | `sampler smp[]`, index from a push constant (what dxil-spirv and BSC emit for a sampler table) | 2,116-2,850 |
  | the same with `nonuniformEXT`, or a sized array `smp[16]` | 2,810-2,880 |
  | combined image sampler array, dynamic index | 2,809 |
  | `sampler smp[]` with a constant index | 230 |
  | one `sampler` binding | 241-313 |
  | immutable sampler | 475 |
  | no sampler (texelFetch) | 134-278 |

  The cost is fixed per dispatch (same at 0, 1 and 16 groups), so it is a per-launch cost of a shader whose sampler
  index is not known at compile time. vkd3d-proton binds the sampler heap the same way.
- **In PBZ**: the profile's 1.1-1.6 us per (mostly empty) dispatch of b67f3f3244c4a20b is this; ~70% of sampled
  compute shaders have it, at ~3,100 dispatches per frame. Draws not measured yet.
- **Fix, opt-in `BEER_BD12_SAMPLER_SETS=1`**: each sampler table of a root signature becomes its own set
  (`BeerD3D12RootLayout.sampler_table_set`, up to 4 tables, 32 single sampler bindings each), bound with
  vkCmdSetDescriptorBufferOffsetsEXT into the sampler heap's buffer at the table's first descriptor
  (`bd12_db_bind_sampler_tables`), so a sampler's binding is its offset in the table and the shader has no computed
  index. Enabled only if the driver lays the 32 bindings out like consecutive heap descriptors. Samplers past slot 32,
  sampler arrays and SM 6.6 SamplerDescriptorHeap[] still read the heap array. Both translators map it
  (d3d12_dxil_translator.c `sampler_cb`, bsc_emit.c); the layout hash includes it, so affected shaders are
  retranslated. Sampler heap buffers got 32 descriptors of slack at the end.
- **Offline result**: BSC output of b67f3f3244c4a20b, heap array 2,264 ns -> table set 205 ns per dispatch.
- **NVIDIA needs set offsets on 64-byte boundaries** (descriptorBufferOffsetAlignment 64, sampler descriptor 4
  bytes), so a set cannot start at an arbitrary table start. Each sampler heap buffer therefore carries, after its
  descriptors, one aligned 128-byte copy ("window") of 32 descriptors per possible table start, kept current by the
  descriptor write/copy paths (`sampler_windows_update`); the table's set is bound at its start's window. Drivers
  whose alignment divides the sampler size bind straight into the heap.
- **PBZ in-game, 2026-12-12** (bamboo path, RT, same settings as the 29.5 fps run; `pbz-smpset-on.log`): **41.7 fps
  standing still** (39-42 over the last 40 s, 596 dispatches + 2,563 indirect per frame, GPU 98%, 190 W) against
  29.5 before; Windows 60. Picture checked by the user and by screenshot: complete, textures filtered normally.
  Baseline is from the 2026-12-10 build; a switch-off run on the same build is still owed.
- **Draws** (`/mnt/hdd2/beer-tools/dispbench/gfxbench`, 2,000 small triangles, fragment shader sampling through a
  sampler array): dynamic sampler index 32 ns/draw, constant 14 ns/draw (144 vs 71 ns with push constants before
  every draw; one constant-index variant also measured 146, so that column is noisy). The per-launch cost is a
  compute-dispatch matter: ~18 ns per draw at most, ~0.02 ms over PBZ's 1,000 draws.
- **Corpus check with the table sets on** (`BSC_SAMPLER_SET=5`, BSC): RE8 6010/6010, Pragmata 1719/1719,
  RE9 3174/3174 translated and valid.
- **RE8 in-game, 2026-12-12** (the 651-dispatch save view, 2-minute runs, `re8-smp0/1`): switch off 145-146 fps,
  switch on 141-145 fps with dips to 103-132 (first run with newly translated shaders; not re-run warm). No gain in
  RE8, so its 1.27 ms gap to Windows is something else; a second warm run is owed to rule out a small loss.

## 2026-12-13 Offline follow-ups to the sampler fix

- **Coverage** (PBZ snapshot, 6,000 root-signature shaders, BSC with table sets on): no shader still reads a sampler
  table through the heap array (compute 2,188 of 4,605 use fixed table samplers, pixel 939 of 1,034, vertex 107 of
  356). Left on the computed index: SM 6.6 `SamplerDescriptorHeap[]` only.
- **dxil-spirv mapping verified offline** with a new harness, `/mnt/hdd2/beer-tools/dxs/dxs <shader.dxil> <layout>
  [out.spv]` (env `BSC_SAMPLER_SET=5`, `DXS_ACCEL=2`): its output for b67f3f3244c4a20b is byte-identical to the
  in-game dump with the switch off, and with it on the shader is valid and costs 63 ns per empty dispatch (631 off).
- **Absolute numbers moved**: today the same benchmark gives 106 ns (fixed sampler) and 630 ns (computed index) where
  2026-12-11 gave 240 and 2,600 (same driver 610.57, after a reboot). The ratio is what holds; in-game the PBZ
  profile had 1.1-1.6 us per mostly empty dispatch.
- **Dispatch stream is otherwise clean**: pipeline rebind, 128-byte push constants and indirect dispatch add nothing
  measurable (59-117 ns per dispatch in every variant). A buffer barrier between dispatches costs 200-900 ns.
- **Running real shaders with 1 group on empty data hangs the GPU context** (Xid 109 CTX SWITCH TIMEOUT, contained
  to the benchmark): scan with 0 groups only.
- **PBZ's Lumen hardware ray tracing compute shaders were off the root-signature path.** 119 of the 121 PBZ shaders
  dumped without a root layout (LumenRadianceCacheHardwareRayTracingCS and the like, logged as RAY-QUERY) take their
  TLAS from `ResourceDescriptorHeap[]`; `rs_resource` had no case for that and failed the translation ("ray-query
  TLAS in a root signature without it"), so they ran with per-draw descriptor sets and the heap mirror (the 7
  bind-desc-sets per frame and the mirror creations in the log). Fix, opt-in `BEER_BD12_RS_HEAP_TLAS=1`
  (`accel_in_heap` 2 in the root layout, so it is part of the translation hash): the TLAS is read from the mutable
  heap like any other heap access. Offline all 121 translate with a corpus layout and validate (119 only with the
  fix). BSC already handled this case. Not run in a game; gain unknown.
- **Scan of all 4,605 compute shaders of the PBZ snapshot** (BSC output, table sets on, 1,850 empty dispatches each,
  `/mnt/hdd2/beer-tools/bsc-corpus/scan.py` -> `scan-on.json`): 4,598 under 80 ns per dispatch (median 52; 33
  without samplers, 53 with), the other 7 at 100-205 ns and all of them 0.9-1.4 MB shaders. No per-dispatch launch
  cost is left in PBZ's root-signature compute shaders.
- **PBZ in-game, 2026-12-13, both switches** (`pbz-both.log`, `pbz-both-prof.log`): 41-42 fps, as with the sampler
  switch alone; with the list profiler 42-43.5. `BEER_BD12_RS_HEAP_TLAS=1` works (0 RAY-QUERY fallback
  translations, 100 before; picture correct per the user) but changes no GPU time. The 7 bind-desc-sets per frame
  and the 7 heap mirrors remain, so they belong to something else (not identified).
- **List profile at 43 fps (23.1 ms/frame, 2 s window, ~86.5 frames)**, ms per frame, old profile in brackets:
  DLSS 3.0 (3.5), Nanite rasterise c0a276462fd3fb3d 2.3 (3.2), AS lists 2.0 (2.1), b67f3f3244c4a20b lists 1.9
  (5.1), draw list 2b41... 1.9 (1.75), compute ba4995... 1.8, TraceFromProbes 127697a222a8e135 1.7 (1.8),
  "no work" lists 2.2 over 112 lists per frame (a list's time runs from its first to its last timestamp, so these
  mostly wait behind earlier work; list times add up to 2,192 ms against 1,888 ms in flight). GPU has nothing in
  flight 5.5% of the time: 1.3 ms per frame in ~70 gaps. 188 lists per frame.
- GPU state during the run: 97% load, 186 W of a 285 W limit, 2,685 of 3,120 MHz, no throttle reason active.
- **Submit pattern benchmark** (`/mnt/hdd2/beer-tools/dispbench/submitbench <cbs> <dispatches> <groups> <loop>`,
  100 command buffers x 30 dispatches, GPU time first to last timestamp): one submit 0.80 ms; one submit per
  command buffer 1.50 (+7 us per submit); signalling a timeline semaphore per submit 1.58; two semaphores per
  submit 1.65; an extra empty signal-only submit after each 2.22 (+6 us each); one queue with each submit waiting
  on the previous semaphore 1.65; two queues alternating without waits 1.53; **two queues alternating, each
  waiting on the other's previous semaphore 8.5 ms (+70 us per cross-queue wait)**. PBZ per frame
  (`[BD12 PROF]`): 52 Execute, 101 submits of which 49 are signal-only, 71 cross-queue Waits. In-game ceiling is the
  measured idle time, 1.3 ms per frame. `BEER_BD12_MQ_LANES=0,0` (all on Vulkan queue 0) is the test; the first
  attempt on 2026-12-13 (`pbz-1q2.log`) never left the menu, so no number yet. The 2026-12-10 single-queue runs
  read 31.6/30.9 against 29.5 and were filed as no change.
- **PBZ single queue in-game, 2026-12-13** (`pbz-1q2.log`, `BEER_BD12_MQ_LANES=0,0` + both switches + list
  profiler): **45.5 fps** standing at the spot (45.0-45.8) against 42-43.5 with the same profiler on three Vulkan
  queues: about 1.1 ms per frame. Gaps over 0.2 ms fell from ~24 ms to ~5 ms per 2 s window; total idle is still
  5.6% (110 ms per 2 s) in ~8,400 gaps of ~13 us, i.e. one per submit (99 submits per frame, 47 of them
  signal-only). Queue operations run in the caller's thread (`queue_push`), so a signal-only submit cannot be merged
  by looking ahead; removing it needs a CPU-side signal chained to the queue's previous submission.
- **Signal-only submits removed: no gain (2026-12-13, opt-in `BEER_BD12_SIGNAL_CPU=1`, leave off).** A Signal with
  nothing pending on its queue is signalled from the CPU when the lane's last submission has retired, else kept and
  delivered by the fence waiter thread or the next look at a fence; blocking waits, held queue operations and queue
  Waits send kept Signals as submissions (`signal_without_submit`, `kept_process_locked` in bd12_com.c).
  First version (kept only with no event waiter): 198,335 of ~215,000 still submitted, 44.5-45 fps. With the
  waiter thread delivering (`pbz-sigcpu2.log`): 148,677 kept, of which 109,711 were sent as submissions anyway
  (PBZ's ~71 queue Waits per frame force them), 27,235 delivered from the CPU; submits 96.8 per frame (102.7),
  **43.5-44 fps against 45.5 without the switch**, vk-submit CPU time 172 ms per 2 s (113), GPU idle unchanged
  (115 ms per 2 s in 8,395 gaps). So the ~13 us gaps are not caused by the signal-only submits. Not pursued:
  dropping a queue Wait whose Signal is kept on the same lane.

## 2026-12-13 Barrier cost by destination stage (offline)

`/mnt/hdd2/beer-tools/dispbench/barrierbench` (2,000 one-group dispatches, one barrier before each, RTX 4070 Ti SUPER,
driver 610.57.04). GPU time per dispatch:

| barrier before each dispatch | ns |
| --- | --- |
| none | 104 |
| memory / buffer / image, any shader, transfer, vertex-input or attachment stages | 870-1,270 |
| destination includes DRAW_INDIRECT (alone, or via ALL_COMMANDS / ALL_GRAPHICS) | 4,100-4,850 |
| ALL_COMMANDS -> compute (ALL_COMMANDS only as source) | 1,240 |
| every stage listed explicitly except DRAW_INDIRECT -> same | 870 |

So the expensive part is the DRAW_INDIRECT destination (~3.4 us extra per barrier), not the barrier type, layout
change or source mask. PBZ records ~1,180 barrier calls per frame (188 are the ALL_COMMANDS barrier each command list
starts with; state COMMON and STREAM_OUT also map to ALL_COMMANDS, INDIRECT_ARGUMENT to DRAW_INDIRECT).

Opt-in `BEER_BD12_LAZY_INDIRECT=1` (bd12_device.c `lazy_indirect_barrier`, `bd12_cmd_indirect_sync`): every barrier
goes out without DRAW_INDIRECT in its destination (ALL_COMMANDS becomes the explicit stage list), a buffer/global
barrier that asked for it marks its command buffer, and one ALL_COMMANDS -> DRAW_INDIRECT barrier is recorded before
the next render pass or indirect dispatch. Builds; **not yet run in a game** (gain depends on how many of the 1,180
barriers carry the indirect destination versus ~270 render passes per frame; the log prints
"[BD12] lazy indirect sync: ..." counts). Whether the measured cost carries over to a frame of mixed draws and
dispatches is not known from the benchmark.

In-game (PBZ bamboo spot, RT, with SAMPLER_SETS + RS_HEAP_TLAS + MQ_LANES=0,0 + profiler, 2026-12-13 19:14):
`BEER_BD12_LAZY_INDIRECT=1` gave **45.0-45.5 fps settled, the same as without it (45.5)**. Picture correct, no errors,
no Xid. About 2.9 barrier calls were rewritten per sync recorded; barrier calls rose from ~1,180 to ~1,308 per frame
(the added syncs). The benchmark's ~3.4 us per draw-indirect destination does not show up as frame time in a real
frame. Leave off.

## 2026-12-13 PBZ acceleration-structure builds are at the driver's rate (checked)

Probe counters (`BEER_DXR_PROBE=1`, "[BD12 RT] BLAS builds: ..."): at the bamboo spot ~218 bottom-level builds per
frame, 98.6% updates, **all in place**, 15,100 primitives and 961 KB per build on average, flags 0x29 (ALLOW_UPDATE |
PREFER_FAST_BUILD | PERFORM_UPDATE); ~61 builds per batch; one full top-level build of ~25,000 instances per frame.

`/mnt/hdd2/beer-tools/dispbench/asbench 218 <triangles>` (same card):

| 218 structures of 20,000 triangles | GPU ms | us each |
| --- | --- | --- |
| full builds, one call | 7.24 | 33.2 |
| updates in place, one call | 0.78 | 3.6 |
| updates in place, one call each | 0.78 | 3.6 |
| updates in place, one call each + AS barrier between | 3.94 | 18.1 |
| updates into a second structure, one call | 1.62 | 7.4 |
| updates in place, shared scratch (serialised) | 3.89 | 17.9 |

Scaled to 15,100 primitives the game's refits should take ~0.6 ms per frame. In game (single queue, lists profile,
45 fps) the two acceleration-structure lists take **0.82 ms per frame** including the top-level build (~0.24 ms in the
per-operation profile). So nothing is lost there; the 2.0 ms seen earlier was on three queues. Batching into one call
does not matter to the driver; a barrier between builds (11-14 us each) or a shared scratch address would.

Per-frame list profile at 45 fps (single queue): DLSS 3.0 ms, compute a276462fd3fb3d (2 lists) 2.6, draws
2b415020102c32 1.7, compute b96155ff0fddb2 1.6, compute 7697a222a8e135 1.5, AS 0.8, b67f3f3244c4a20b 0.7.

## 2026-12-13 PBZ hot compute shaders: dxil-spirv vs BSC in game (same GPU time)

The game as the replay harness: `BEER_SHADER_TRANSLATOR=beer` with `BEER_BSC_ONLY=` the eight hottest compute shaders
(c0a276462fd3fb3d, 6eb96155ff0fddb2, 127697a222a8e135, 8e94704ad8438c25, ad4e16e3a4e6642f, d0a763ca8286092d,
a0b6ac4c986c1695, 5dd009bd7f0efda2), lists profile, bamboo spot, 12 steady windows each, ms per frame:

| list (first shader) | dxil-spirv | BSC on the eight |
| --- | --- | --- |
| compute a276462fd3fb3d (2 lists) | 2.61 | 2.49 |
| compute b96155ff0fddb2 (tagged 6f7b122310bb6f in the BSC run) | 1.60 | 1.52 |
| compute 7697a222a8e135 | 1.46 | 1.38 |
| compute d009bd7f0efda2 (tagged b9ad29e22a10bd) | 0.48 | 0.50 |
| DLSS | 2.99 | 3.09 |
| all lists | 18.10 | 18.23 |

Picture identical (user). Two independent translators land within 5% of each other on every hot list and the frame
total is the same, so the instruction-level code is not where milliseconds are lost. What both share is the binding
model (heap arrays, SSBO array + offsets buffer, root data as push constants).

## 2026-12-13 Buffer binding model costs nothing in the shader (offline)

`/mnt/hdd2/beer-tools/dispbench/bindbench <groups> <reads> <log2 elements>`: one compute dispatch whose threads make
dependent reads from one buffer and write another, with the buffers reached five ways (GPU ms, RTX 4070 Ti SUPER):

| buffers reached through | 16384 groups, 64 reads, 16 MiB | same, 16 KiB (cache-resident) | 65536 groups, 4 reads |
| --- | --- | --- | --- |
| bound directly | 4.090 | 0.118 | 0.996 |
| heap array, index from push constants | 4.087 | 0.118 | 0.997 |
| heap array + offsets buffer (Beer's model) | 4.096 | 0.119 | 0.997 |
| raw buffer addresses | 3.983 | 0.118 | 0.996 |
| heap array, nonuniform index | 3.979 | 0.118 | 0.996 |

All within 3%. The benchmark binds with ordinary descriptor sets, not descriptor buffers, and covers buffers only
(not textures or the per-dispatch launch cost, which hotbench covers).

## 2026-12-13 Render area of attachment-less passes costs nothing (offline)

`/mnt/hdd2/beer-tools/dispbench/nabench`: draws in a render pass with no attachments (Nanite hardware raster; Beer
uses a 16384x16384 render area there, ~5 such passes per frame in PBZ, pass-Mpixels 1,464 per frame) take the same
GPU time with a 2560x1440, 4096^2, 8192^2 or 16384^2 render area (0.143 ms for 200,000 small triangles, 0.774 ms for
2,000 large ones, 50 empty passes 0.002 ms).

## 2026-12-13 PBZ barrier diagnostics (BEER_BD12_BARRIER_TEST)

Clue: Windows 60 fps at ~216 W, Beer 45 fps at 186 W with 97% utilisation.
- `=2` (memory and buffer barriers dropped, image transitions do not wait): the game crashed about a minute in,
  before gameplay (access violation on GameThread at img+0x15b2b64, no Xid). No numbers.
- `=4` (all barriers kept, image transitions do not wait for earlier work): **45.5 fps, 187 W, lists 18.3 vs 18.7
  ms/frame** - no change; picture much greener than it should be (expected breakage). Waiting in image transitions is
  not the gap.
- `=1` (memory and buffer barriers dropped, image transitions kept): hung while loading the save (GPU 100% at 103 W,
  no Xid when stopped). No gameplay numbers. PBZ cannot run without its buffer ordering, so this diagnostic cannot
  bound the cost of memory/buffer barriers in this game; it would need a selective version (per barrier site).

## 2026-12-14 Open: file I/O and installer throughput slower than Proton

User report: the RDR2 FitGirl installer runs much faster under Proton than under Beer. This matches their
experience of game load times, which are longer on Beer from both HDD and SSD. Not measured yet. Leads seen in the
Beer installer log (`/mnt/hdd2/beer-trace/rdr2-setup-04.log`):
- Every child process starts the full loader. That includes console tools such as `countdown.exe`, `x5.exe`,
  `fart.exe` and `cmd.exe`, which the installer runs thousands of times. Each start sets up the Vulkan renderer, FMOD
  audio and D3D11 COM objects, plus a control socket. Console programs that import no graphics DLLs could skip all of
  that.
- `hpatchz` (`x5.exe`) took 260.6 s to patch `anim_0.rpf` (4.1 GB). Compare against the same step under Proton.
- `[TRIM] malloc_trim` runs repeatedly during long extractions.
- Next steps:
  - Time `ReadFile`/`WriteFile` sizes and counts, and any extra copies through the handle layer, against native `dd`
    on the same files.
  - Check whether unbuffered or overlapped reads (`FILE_FLAG_NO_BUFFERING`, `OVERLAPPED`) are serialised or split
    into small reads.

## 2026-12-16 File I/O measured (RDR2 on HDD, RE8 on ntfs-3g)

New diagnostics: `BEER_API_TRACE=1 BEER_API_STATS=time` (per-API host time every 5 s, top 40, with /proc/self/io disk
reads and CPU time; dircache lookups/rebuilds/lock wait; GetFileAttributes calls over 1 ms with their path and per-step
times) and `BEER_READ_TRACE=<file>` (one line per file ReadFile: time, thread, handle, offset, size, result, how it ran
s/o/i/q, duration, path).

- **RDR2 story load from the HDD (/dev/sda, ext4, page cache evicted first) is seek-bound by the game's own pattern.**
  One streaming thread does almost every read (33.6 s busy of 34.8 s), back to back (5-20 us apart), synchronous
  positioned reads on handles opened without FILE_FLAG_OVERLAPPED (Beer passes the flag through correctly; it is
  simply not used), 8 KB-512 KB each, offsets jumping 3-14 MB: median 5.6 ms, p90 20 ms, ~45 MB/s. The menu phase is
  thousands of 8-600 byte header reads, each a seek when not cached. Wine reads the same way (pread), so this is not
  Beer-specific; only queue depth would help and the game never issues more than one read at a time.
- **RE8 (ntfs-3g FUSE on NVMe, warm cache): file APIs are not the load bottleneck.** 66 MB came from disk; the load is
  ~4.7 cores of CPU. ReadFile totals ~3 s of thread time over the load (256 KB cached reads at ~1 GB/s = the ntfs-3g
  daemon round trip, not the page cache). GetFileAttributes: ~20k probes of loose files under natives/STM (a folder
  that does not exist), 115-215 us each, ~4 s of thread time; the dircache is not involved (15 ms total, no lock wait).
  Each probe was ~25 FUSE lookups (lstat of every prefix, twice). ntfs-3g serves them one at a time, shared with all
  game reads, so they queue (1-4 ms outliers).
- **Fixes (default on):** GetFileAttributes reuses its first resolve for the parent check instead of resolving again;
  the resolver, when the exact path is missing, starts the case-insensitive walk at the deepest existing prefix instead
  of lstat-ing every component from the root (`BEER_RESOLVE_FULL_WALK=1` = old walk; `BEER_RESOLVE_CHECK=1` resolves
  both ways and logs differences: 60,000 RE8 paths, 0 differ). Load-phase probe cost 213 -> 134 us; in-game probes
  unchanged (~113 us, now ~5-7 lookups through the daemon).
- **Biggest lever outside Beer:** the kernel ntfs3 driver instead of ntfs-3g for game partitions (applies to Proton too).
- Still open: the FitGirl installer (child-process start-up cost per console tool, see 2026-12-14), and RE8's CPU-bound
  load against Proton on the same partition (rchar 37 GB in 25 s = ffmpeg decoded-video pipes).

### 2026-12-16 (later) RE8 save load (Beer ~3 s, Windows/Proton <=1 s) and NVIDIA pipeline compiles

- **Pipeline compiles every run on NVIDIA (found, opt-in fix).** `BEER_BD12_SPV_HASH_LOG=<file>` (new) logs a hash
  per final shader module and the time of each vkCreate*Pipelines. Two runs to the title hand the driver identical
  SPIR-V (all 3,328 modules match), yet ~1,000-2,500 pipelines per run take >5 ms (10-20 s of compiling), a
  different subset each run, and NVIDIA's disk cache barely grows. A 10 GB `__GL_SHADER_DISK_CACHE_SIZE` made no
  difference. Creating pipelines with no VkPipelineCache (`BEER_BD12_PIPELINE_CACHE_NULL=1`, new, opt-in): 1,346 slow
  creations / 10.7 s -> 32 / 1.1 s for the same 27,321 pipelines, repeatable. With the in-memory cache object passed,
  NVIDIA compiles instead of serving its own disk cache. Other games not tested yet; candidate for default-on on
  NVIDIA once checked (PBZ, RE9, Pragmata).
- **Save load still ~3 s with that on (user timing).** Ruled out in the load window: file reads (346 MB from page
  cache, 0.19 s of read time), pipeline creation (none slow after start-up), frame rate (250-290 fps, no frame over
  50 ms), the enemy-health mod (A/B, same time; it reads /proc/self/mem at ~1.6 GB/s = the rchar figure), CPU (no
  thread above ~40% of a core). Per-API time in the load window adds <1 s of thread time over dozens of threads.
  So the load waits on something not yet measured: next is a wall-clock wait profile (which handle/event each loading
  thread blocks on, and who signals it), or GPU-side upload/copy queue time.

## 2026-12-16 RDR2 Vulkan renderer: real speed without vsync

The user's "60 fps on Vulkan / 20 on DX12" were vsync numbers: the monitor is 179.94 Hz and RDR2 has vSync=1
(FIFO, game present mode 2), so the rate snaps to 180/n (60 = 180/3, 20 = 180/9). New measurement switch
`BEER_VK_PRESENT_MODE=immediate|mailbox|fifo` (vulkan_map.c) replaces the game's present mode; the log line
"[VKMAP] swapchain ..., game present mode N, used M" shows both.

RDR2 build 1311, Vulkan renderer, Ultra preset-ish, 2560x1440, TAA high, sitting on a rock above a river valley
(story mode), `BEER_VK_PRESENT_MODE=immediate`: **96-104 fps (overlay 98, 10.2 ms), GPU 99%, 244 W, 2,685 MHz**,
VRAM 6.1 GB. Per frame: 870 draws + 2,429 indirect draws, 1,070 dispatches, 127 render passes, 2,382 image barriers,
4,293 descriptor-set binds, 3 submits (117 command buffers). GPU-bound; the game's own Vulkan runs on the driver
through Beer's bridge with no translation. This is the control for the DX12 renderer at the same spot.

## 2026-12-16 RDR2 DX12 renderer: CPU-bound in per-draw descriptor sets (DXBC shaders miss the root-signature path)

Same rock, `BEER_PRESENT_MODE=immediate`, lists + CPU profile: **31 fps (32.6 ms), GPU busy only 43% of the time
(1.1 s idle per 2 s in ~67 long gaps), 110 W** vs Vulkan 100 fps / 99% / 244 W. Per-frame work is nearly the same as
the Vulkan renderer (853 + 2,348 indirect draws, 1,000 dispatches; 301 render passes vs 127, 2,455 barrier calls vs
316). Picture correct.

Cause: `[BD12] root-push graphics pipelines: 0 of 1800`, `compute 0 of 600`. RDR2's D3D12 shaders are DXBC (SM 5.x);
`translate_rs` (d3d12_shader_translator.c) accepts only DXIL (`!beer_d3d12_is_dxil -> NULL`), so every RDR2 pipeline
falls back to per-draw descriptor sets through vkd3d-shader. CPU profile per 2 s: resolve 4,126 ms over 266,397
resolves (15.5 us each, ~8,300 per frame), update-sets 261 ms, resolve cache hit 2,871 vs miss 270,717 (229,349
"state changed": root tables change every draw, 380k graphics table changes per 2 s), game descriptor writes
(Create*View) 1.0 M = 152 ms, descriptor copies 450 k = 142 ms. The 8 recording threads each sit at ~28% CPU,
mostly in resolve, and the GPU waits for them.

Applies to every D3D12 game with DXBC shaders, not RDR2 only; DXIL games (RE8, PBZ, Pragmata, RE9) already take the
root-signature path, which is why they never showed this. Fix directions: (1) give DXBC shaders the descriptor-heap
model (vkd3d-shader's descriptor offset info: heap arrays indexed by root-table offsets from push constants, as
upstream vkd3d does for its virtual heaps), so they use the same descriptor-buffer path as DXIL; (2) meanwhile make
the per-draw resolve cheaper (cache per root table instead of per bind-state epoch, skip unchanged tables).

### Fix: DXBC shaders on the root-signature path (`BEER_BD12_DXBC_RS=1`, opt-in)

dxil-spirv parses DXBC containers too (its DXBC frontend, which vkd3d-proton uses for all DXBC shaders), so
`translate_rs` now lets DXBC through when the switch is on (BSC stays DXIL-only; mesh linking stays DXIL-only).
Refused DXBC shaders log "[DXBC-RS] <hash> not translated ..." and, with BEER_DUMP_SHADERS, dump
<hash>.rsfail.dxbc/.layout; a running count is logged.

Offline: all 722 Sifu DXBC shaders (/mnt/hdd2/beer-trace/sifu-shaders) translate with a generic root layout
(/mnt/hdd2/beer-tools/dxbc-rs/generic.layout) and all 722 pass spirv-val (vulkan1.3, scalar block layout).

**RDR2 in game, same rock, vsync off: 31 -> 57-60 fps** (overlay 59, 17.0 ms). 2,600 of 2,600 graphics pipelines and
every compute pipeline on the root-signature path, 2,000 DXBC shaders translated, 0 refused; resolve 0 (was 4.1 s per
2 s), bind-desc-sets 1 per frame (was 4,116); GPU now busy 95% at 169 W (was 43% at 110 W). Picture correct
(screenshot; user to confirm), no errors, no Xid. The run dumped the RDR2 shaders with real layouts to
/mnt/hdd2/beer-trace/rdr2-dxbcrs-sh.

Next gap (Vulkan renderer 100 fps at 244 W, same work): DX12 records 267 render passes per frame vs 127 and moves
726 Mpixels of attachment loads/stores per frame vs 336 (pass-loads 655), and 2,456 barrier calls vs 316. Render-pass
splitting with load/store of attachments is the next lead, generic to Beer's D3D12 path.

## 2026-12-16 SIFU: occlusion queries ended every render pass (`BEER_BD12_QUERY_IN_PASS=1`, opt-in)

SIFU (UE4, DXBC, with BEER_BD12_DXBC_RS=1: 1,400/1,400 pipelines on the root-signature path, picture correct) ran
~51 fps at the alley: 16,000 draws and **7,600 render passes per frame**, 28 Gpixels of attachment area per frame,
one list 83% of GPU time, GPU "busy" 96% at only 91 W. BEER_BD12_PASS_SITES=1 (new diagnostic: counts the callers
that end render passes, printed as loader offsets for addr2line) showed all 27 M ended passes came from
cl_end_query -> bd12_cmd_end_query: UE4 wraps nearly every draw in an occlusion query, and Beer recorded
reset+begin and end outside a pass (vkCmdResetQueryPool is not allowed inside one).

Fix: slots start reset (host reset at heap creation) and a ResolveQueryData resets the slots it read (one barrier,
then vkCmdResetQueryPool, outside a pass). BeginQuery on a reset slot no longer ends the pass; the query begins with
the next draw inside that draw's pass and EndQuery ends it there (a pass closing first ends it early, logged; a slot
reused without a resolve takes the old path). Result, same alley: render passes 7,600 -> 76 per frame, 51 -> ~250 fps
standing still, 75-270 fps moving around; no early-ended queries, no errors, user saw nothing wrong while moving.
Draw count fell 16,000 -> ~2,000 (occlusion culling now effective, or the view differed; to check with
BEER_BD12_OCCLUSION_VISIBLE=1 if anything ever goes missing).

Also added and measured: BEER_BD12_RT_KEEP=1 (OMSetRenderTargets with unchanged targets keeps the pass open): no
change in SIFU (queries were the splitter). BEER_BD12_BARRIER_DEFER=1 (ResourceBarrier batches merge until the next
GPU command): built, untested in game; RDR2 is the candidate (2,456 barrier calls/frame vs 316 on its Vulkan path).

Offline checks (2026-12-16 night): all 1,896 RDR2 DXBC shaders dumped by the in-game run (real root layouts,
/mnt/hdd2/beer-trace/rdr2-dxbcrs-sh) pass spirv-val (vulkan1.3, scalar layout), 0 invalid. QUERY_IN_PASS review: every
draw kind goes through prepare_graphics, so lazy query starts cover indirect and mesh draws; fixed one hang risk (a
second ResolveQueryData of slots already reset would have copied with WAIT_BIT from never-available queries: a reset
now also clears the slot's written mark, so a repeat resolve zero-fills).

RE8 (same save, same per-frame counts as 12-12): 114-121 fps vs 146 on 12-12, with or without the new switches (119
with QUERY_IN_PASS + BARRIER_DEFER). Cause found outside Beer: the GPU's PCIe link sat at gen1 (2.5 GT/s) x16 under
full load after the 12-16 boot. Re-measure after a power cycle before comparing anything against older baselines.

**Default-on (2026-12-16, user's call):** BEER_BD12_DXBC_RS is now on unless set to 0, after RDR2 and SIFU passed (all
pipelines root-push, pictures correct, SIFU's visual bugs gone, 2,618 shaders valid).

**After the power cycle (2026-12-17):** the PCIe link reaches gen4 x16 under load again (39 of 40 samples; gen1 only at
idle). RE8, same save, current build with default switches: 140-144 fps (`re8-postboot2-vkc.txt`), per-frame counts
unchanged (650 dispatches, 50 passes, 134 barrier calls). So the 12-16 drop to 114-121 was the link, not Beer.

## RDR2 camp spot: DX12 through Beer vs RDR2's own Vulkan renderer (2026-12-21)

The spot is where the story save loads (camp), settings Ultra-ish at 2560x1440, vSync=0 in system.xml. Both renderers
were measured through the vkcount layer at the same spot, so this is like-for-like on the same machine. Run-to-run
noise is about ±2 fps.

| | Beer DX12 | native Vulkan |
|---|---|---|
| fps (no timestamps) | 87-92 (~10.9 ms) | 118.8 (8.4 ms) |
| render passes / pass Mpixels per frame | ~306 / ~860 | ~114-120 / ~300 |
| barrier calls / image barriers per frame | 2,448 / 2,553 | 290-300 / 2,176-2,200 |
| bind compute pipeline per frame | 990 | 279 |
| dispatches / draws (direct + indirect) | ~977 / ~1,170 + 2,260 | ~975 / ~1,160 + 2,260 |

**GPU timestamps (new: vkcount `BEER_VKCOUNT_TS=1`, see below):**

| | Beer DX12 | native Vulkan |
|---|---|---|
| command buffer GPU time per frame | 10.93 ms | 8.67 ms |
| inside render passes | 6.11 ms | 5.29 ms |
| outside render passes (compute, copies, barriers) | **4.82 ms** | **3.38 ms** |

With timestamps on, native drops to 102 fps (117 command buffers per frame), while Beer stays at 88.

So the 2.25 ms gap splits as follows:
- About **1.4 ms is outside passes.** That work is the same ~975 dispatches and the same copies on both renderers. The
  big difference there is barrier calls: 2,448 against ~300. Each barrier call between dispatches drains the GPU, so
  Beer runs dispatches one after another that the native path lets overlap. The barriers themselves are almost the
  same count (2,553 against 2,200 image barriers); the native renderer just groups them into far fewer calls. Image
  layout transitions are not the cost (`BARRIER_TEST=4` gained ≤0.4 ms).
- About **0.8 ms is inside passes.** The shadow passes (2048x8192) are equal: 1.32 against 1.31 ms. The rest is in
  the 2560x1440 passes, split into ~280 passes against ~50.

**Ruled out at this spot (each within noise):**

| Switch | fps | What changed |
|---|---|---|
| `BEER_BD12_RT_KEEP=1` | 88.2 | passes 305 → 144, Mpixels 860 → 327 |
| `RT_KEEP=2` (compares image views) | adds nothing | every kept case was already an exact descriptor match |
| `BARRIER_DEFER=1` | 90.7 | barrier calls only 2,448 → 2,372: the game's barriers sit between GPU commands, so there is nothing to merge in place |
| `SAMPLER_SETS=1` | 92.0 | none beyond noise |

**Barrier histogram (`BEER_BD12_BARRIER_STATS=1`):**
- About 80% are UNORDERED_ACCESS ↔ NON_PIXEL|PIXEL_SHADER_RESOURCE transitions, ~2,000 per frame.
- Barriers per ResourceBarrier call: 1 → 104k, 2 → 51k, 3 → 12.6k, 4+ → 31.7k.

**Next step this points to:** cut the barrier drains between compute dispatches. Options:
- Skip or relax UAV↔SRV transitions on images whose Vulkan layout is GENERAL either way. That leaves an execution
  dependency only, and it could be limited to the stages actually involved: COMPUTE→COMPUTE instead of ALL_COMMANDS.
- Check the stage masks Beer emits for these barriers. If they are ALL_COMMANDS, narrowing them may be the cheapest
  win.
- Merge across a dispatch when no dispatch in between reads the resource. This needs dependency tracking.

Also worth a look: 990 compute pipeline binds against 279 (redundant binds of the same pipeline).

**New diagnostics (all off by default):**
- `BEER_BD12_RT_KEEP=2`, which compares image views.
- `rt-set-in-pass(same/same-views/other)` counters in the `[BD12 PROF]` line.
- `BEER_BD12_BARRIER_STATS=1` in bd12_com_list.c.
- vkcount `BEER_VKCOUNT_TS=1` (/mnt/hdd2/beer-tools/vkcount): GPU time per frame of command buffers, inside vs outside
  render passes, and the top passes grouped by extent and attachments (col=99 means a VkRenderPass, where the depth
  field is the clear count). It works for any Vulkan application, so it can compare renderers directly.

**Traps:**
- Switching RDR2 to Vulkan needs API=kSettingAPI_Vulkan **and** videoCardDescription "NVIDIA NVIDIA GeForce RTX 4070
  Ti SUPER". Otherwise the game resets everything to Low at 720p.
- RDR2's Vulkan renderer paces itself to 60 fps unless vSync=0 is set in system.xml. The present-mode override does
  not affect this.
- The first Vulkan load after a switch takes minutes. Settle at least 200 s before measuring.
- system.xml is back to the user's original (DX12, vSync 1); the backup is in the session scratchpad.

## 2026-12-25 PBZ bamboo spot: RT vs path tracing, and path tracing renders wrong

- Windows had frame generation **off** in the 60 fps (RT) / 58 fps (PT) screenshots (user, 12-25), so both are real
  frames.
- Beer, same spot, fast switches (SAMPLER_SETS, RS_HEAP_TLAS, MQ_LANES=0,0), dxil-spirv: **RT 45.5 fps, GPU 97%,
  ~191 W** (Windows 60 fps, 98%, 216 W); **PT 49-50 fps, ~183 W** (Windows 58). The PT gap (~3 ms) is smaller than the
  RT gap (~5.5 ms), but the PT picture is wrong, so its figure may not be the real cost.
- **PT picture is broken** (screenshots `~/Pictures/Beer/PBZ-20261225-221444.png`, `-222327.png`, `-230029.png`):
  mostly black shading with coloured 2-3 px speckles on a regular grid, fixed horizontal bands of displaced image,
  a green stripe at the bottom edge. RT mode at the same spot is right.
- Ruled out (one in-game run each, same broken picture):
  - the 12-24 per-mode binding change (`BEER_DXIL_RT_PER_MODE=0` = old behaviour);
  - mixed storage/texel buffer modes between RT libraries (`BEER_DXIL_RT_SSBO=1`, all libraries storage buffers).
- Not yet tested: plain defaults without the three fast switches (run g reached only the menu); BSC for the RT
  libraries; `BEER_BD12_MIRROR_SAMPLER_GEN=1`. PT adds two DispatchRays per frame (5 vs 3) over RT; the PT-only
  raygen libraries (GenerateInitialSamplesGIRGS, ApplyTemporal/SpatialResamplingGIRGS, EvaluateSampledGlobalLightingRGS)
  read and write their buffers through the heap mirror (set 1) as R32ui texel buffers.
- Side effects found: changing the RT buffer mode makes every RT pipeline new; the RT pipeline cache then held both
  sets (1.2 -> 1.95 GB), is loaded whole into memory and copied on every save, and the run hit its 11 GB cap. The
  mixed file is kept as `rtpipelines-PBZ.exe.bin.mixed-1225.bak` in the cache folder; the live cache was rebuilt
  (about 80 MB after the runs above). PT's large pipelines take 18-28 s each in vkCreateRayTracingPipelines the first
  time. One run crashed at 142 s (GameThread, write to address 0 at img+0x15b2b64) while state objects were built;
  it did not repeat on the next launch.
- **Later the same night (run i, plain defaults, live toggles by the user):**
  - Plain defaults (no fast switches): PT still broken, 43.8 fps. The three fast switches are not the cause.
  - PT + DLAA (render = output 2560x1440): the dark band (it ended at row 604 = 1440 - 836) and the green bottom
    stripe disappear; the picture stays too dark with faint speckles. 27 fps.
  - PT + TSR (DLSS and ray reconstruction off; `PBZ-20261225-233835.png`): geometry and texture detail right, but
    every object is lit in its own flat rainbow colour, far too bright; 7 DispatchRays per frame, 20.5 fps.
  - RT + TSR: picture right.
  - So the path tracer's lighting itself is garbage; ray reconstruction rejects most of it (black + speckles).
    Suspects, in order: (1) hit-group records in PT mode (thousands of distinct MaterialCHS; Lumen RT mode uses one
    material shader for everything, so a wrong record-to-group mapping or wrong local root data would be invisible
    there): identifier translation across pipelines after AddToStateObject, and local root arguments;
    (2) the light data the PT raygen shaders sample.
- Intermittent crash on level entry, 2 of 9 launches (runs b and h): access violation writing address 0 at
  img+0x15b2b64 on GameThread, right after `AddToStateObject` / "descriptor heap mirror created". Not investigated.

## 2026-12-26 (night) PBZ path tracing: what the broken picture is, and what is ruled out

Tools added (all diagnostic, default off): `BEER_DXR_LIVE=<file>` (names each ray generation shader at its first
dispatch; a line with part of a name drops that pass; a line `cap <n>` reads the pass's miss and hit tables back from
the GPU, needs `BEER_DXR_SBT_CHECK=miss`), `BEER_DXR_DUMP_MATCH` + `BEER_DXR_DUMP_TO` (one export's SPIR-V per pipeline
shape), stage log for pipelines with more than 50 libraries.

- PT + DLSS-RR dispatches six ray generation shaders. Dropping **RayGen_484ccc02d7e2cd84 =
  EvaluateSampledGlobalLightingRGS** (743x418, half resolution) alone gives a clean picture (minus its lighting);
  dropping any other does not. It shades from reservoirs written by RayGen_2045c2b86ca630e5 (the sampling pass, 10
  groups, traced against the material hit table). The speckles move every frame: about 1 pixel in 16 gets a valid,
  over-bright sample.
- Same result with BSC for the libraries (and BSC fails to create the 384-group pipeline, error -3: open).
- Table readback in game: the sampling pass's **hit table holds identifiers that are not in the bound 384-group
  pipeline** (`HitGroup_22fec640ab844638`, `HitGroup_89586082fa794aac`, ...: they come from the one-group state
  objects UE compiles each material in). The table is in a GPU-only buffer, so `sbt_fix_region` cannot rewrite it.
  NVIDIA handles look like process-wide indices and identical code gets the same handle in any pipeline (`Miss_1aaa`
  is 0x10 everywhere), so the mismatch exists because the same shader is different SPIR-V per pipeline: binding
  numbers from the running count, push words from the running count, and `bd12_densify_bindings` in
  `bd12_rtpipe.c`.
- Opt-in work so far: `BEER_BD12_RT_STABLE_CODE=1` (process-wide binding numbers and push words for DXR libraries, no
  densify) and `BEER_BD12_RT_HANDLE_REPLAY=1` (the same plus capture/replay handles). With either, the game's render
  thread hangs (120 s) when the first large PT pipeline is built: **not yet located** (stage log is in). Replay
  without stable code: 306 of 384 kept, picture unchanged. Replay by name only: NVIDIA refuses (-3).
- Not the cause: fast switches, per-mode bindings, RT buffer mode, miss identifiers of the small pipelines.
- Each change of mode adds a full set of PT pipelines to `rtpipelines-PBZ.exe.bin`; delete it before a run that
  changes translation, or memory runs out (1.5 GB cache -> OOM kill).
- The manager process grew to 2.2 GB resident + 1.3 GB swapped after ~25 launches in one session (log retention?):
  restart it; look for the leak.
- Intermittent GameThread crash at img+0x15b2b64 (write through a null global) seen 3 of ~25 launches, at boot or
  level entry.
- 02:45 follow-up: with `BEER_BD12_RT_STABLE_CODE=1` the stage log shows the hang is inside
  `vkCreateRayTracingPipelinesKHR` for the first 240-library pipeline (translation, layout and modules all finish).
  Creation is now serialised under the switch (`BEER_BD12_RT_CREATE_SERIAL=0` turns that off) on the guess that the
  driver blocks when the same SPIR-V is compiled concurrently in small and large pipelines; **not yet tested through a
  level load** (two launches sat at the menu until their caps). Serialising makes the menu's background precompile
  very slow (7-10 s queue wait per pipeline, 1,200-2,300 pipelines); if it does cure the hang, serialise only the
  large pipelines. `rtpipelines-PBZ.exe.bin` currently holds stable-code pipelines only (~0.5 GB): keep it for runs
  with the switch, delete it for runs without. Unit tests (test-bd12-rt, test-d3d12v) pass on this build.

## 2026-12-26 (afternoon) PBZ path tracing: wrong bindings in every shader but the first

Found offline (`/mnt/hdd2/beer-tools/rtpipe-offline/rt_big.c` builds PBZ-shaped pipelines from the `BEER_DXR_DUMP` files).

- **Last night's "hang" was a slow compile, not a hang.** Build time is linear in the number of libraries.
- **Bug (in the tree since 388b571, 2026-10-26):** the dense renumbering loop in `bd12_rtpipe.c` `build()` overwrote the
  source binding numbers after the first shader, so every later shader of a ray tracing pipeline kept numbers (256+) that
  are not in the descriptor layout. Fixed; a check logs "N bindings are not in the layout" if it happens again.
- `BEER_BD12_RT_STABLE_CODE=1` avoided the bug by skipping the renumbering, which is why it alone compiled "slowly":
  the default was fast because the driver compiled shaders with missing resources.
- Correct pipelines compile ~1.8x slower on one thread: 240 materials take 66 s. `BEER_BD12_RT_DEFERRED=1` (opt-in)
  compiles through a deferred host operation with up to 12 threads: 10.5 s.
- `make test-bd12-rt` (also with the switch) and `make test-d3d12v` pass. In-game check: run pbz-1226-e.
- Whether foreign hit-group identifiers (previous section) also matter is still open.

### Result, 15:56: PBZ path tracing renders correctly (run pbz-1226-f)

- Screenshot `~/Pictures/Beer/PBZ-20261226-155620.png` (bamboo spot, path tracing): clean, no speckles, no dark band.
- Run pbz-1226-e, binding fix alone: GPU hang (Xid 109) seconds after the level appeared. Offline, only 5 of 40 hit-group
  identifiers were equal between one-material pipelines and the large one; `BEER_BD12_RT_STABLE_CODE=1` does not change that.
- With `BEER_BD12_RT_HANDLE_REPLAY=1` 100 of 100 are equal, also with small and large pipelines built at the same time
  (`rt_ids.c`), and in game every captured hit record names a group of the bound pipeline. No hang in this run.
- Replay no longer builds one pipeline at a time: only pipelines sharing a group whose handle is unknown wait
  (`replay_claim`). `BEER_BD12_RT_CREATE_SERIAL=1` forces the old way.
- Needed for PBZ path tracing: `BEER_BD12_RT_HANDLE_REPLAY=1 BEER_BD12_RT_DEFERRED=1` (both still opt-in).
- Frame rate 26.6 fps at 98% GPU, 136 W, measured WITH `BEER_VK_CHECKPOINTS=1` and the shader table capture on: not a
  valid number. The older ~50 fps was with shaders that had no resources. Clean measurement owed.
- Memory peaked at ~10.7 GB resident during the cold load, plus swap: close to the 11 GB cap.

### Freeze when turning, and linked pipelines (16:00-)

- Turning brought one new material into view: UE asked for its pipeline with 385 instead of 384 groups, and Beer compiled all
  of it again (27.2 s, on 12 threads). During it the memory guard paused the game (cgroup 10337/10588 MB), without auto-resume.
- `BEER_BD12_RT_LIBRARIES=1` (opt-in, needs `BEER_BD12_RT_HANDLE_REPLAY=1`): every group is a pipeline library, compiled once
  and linked; translations of those libraries are kept (~53 MB for 351 materials). Offline (`rt_grow.c`): 350 + 1 materials
  0.39 s, link 2 ms, all identifiers kept. `make test-bd12-rt` (also with the switches) and `make test-d3d12v` pass.
- Open: ray tracing speed of linked against whole pipelines; memory at level load.

### Identifiers given out twice; linked pipelines redesigned (16:10-16:20)

- Run pbz-1226-g: the 240-group pipeline failed with -3, linked and whole. Offline (`rt_reuse.c`): NVIDIA gives the handle of
  a destroyed pipeline to the next one (three materials with the same handle), and a pipeline asking for duplicates fails.
  PBZ releases its one-material state objects, so `BEER_BD12_RT_HANDLE_REPLAY=1` is unsafe; the good run f was luck.
- `BEER_BD12_RT_LIBRARIES=1` no longer uses capture/replay. Every shader group is a pipeline library, compiled once (before:
  once in its own state object and again in the large one); `VK_EXT_pipeline_library_group_handles` makes its handle valid in
  every pipeline that links it. One fixed layout with 32 bindings per kind of descriptor. Libraries in use plus the 400
  released last are kept (~2.5 MB each).
- DXIL libraries declare global constant buffers unbounded; Beer bound 256 descriptors for each. In this mode: one, when
  the SPIR-V variable is not an array.
- Offline: 60 materials already seen link in 0.2 s, +1 material 0.4 s, 386 materials +1 0.5 s; identifiers equal and unique
  also after releases (`rt_evict.c`). `make test-bd12-rt` (also with the switch) and `make test-d3d12v` pass.

### In-game result (run pbz-1226-h, 16:21): path tracing works, no freeze

- `BEER_BD12_RT_LIBRARIES=1 BEER_BD12_RT_DEFERRED=1`, no diagnostics except the vkcount layer. Picture clean in two places
  (`~/Pictures/Beer/PBZ-20261226-162131.png` and run f's bamboo spot).
- 240-, 384- and 385-group pipelines: 0 compiled, linked in 4-14 ms (384 -> 385 is the turn that froze run f for 27 s).
- Path tracing at the bamboo spot 41.7-41.9 fps (Windows 58), 43-58 elsewhere; GPU 97 %, 190 W (Windows ~216 W).
- Resident 7.7 GB + 2 GB swap (run f: ~10.7 GB peak). No memory guard pause, no Xid.
- Short hitches remain: ray generation pipelines link in 185-390 ms, a few one-material builds take 1-2 s.
- Next: RT fps at the same spot, then the GPU-side gap; other RT games before these switches become default.

### White blocks and flicker in the fog: missing flush after DispatchRays (16:25-17:05)

- Lake/pier, RT and PT: ~5 % of the fog cells per bad frame got hundreds of times too much light, then faded (history 0.95).
  The colour matches sunlight, so the bad input is the ray-traced shadow volume (R16F 47x27x64, raygen 10f2bbcd4a2a2d6f),
  read by cs 7dee346c39fbd443. Its contents are right when read later.
- Live modes (control command `gfx_rt_sync`), one run: off = blocks (3 of 3); execution-only wait = still wrong; ray tracing
  writes -> shader reads memory barrier right after DispatchRays (mode 1) = correct; full barrier (mode 2) = correct.
- Fix, default on: mode 1 (`BEER_BD12_RT_SYNC=0` turns it off). User: stable in RT and PT. Lake, RT: 59-60 fps.
- Not explained: the application's image barrier (8 -> 40) already has the ray tracing stage and storage writes in its source.
  Modes 4 (add RT writes -> reads to the application's barrier) and 5 (its own masks as a memory barrier) do not work: run m,
  alternating with mode 1, fog contrast (std. dev. of the mist area) 10-15 for modes 0/4/5, 5-8 for mode 1 (4 of 4). So the
  wait must come right after DispatchRays, not at the application's barrier; what goes wrong in between is not known.
- Not the cause: alias discard (`BEER_BD12_ALIAS_DISCARD=0` changed nothing).
- `make test-bd12-rt` and `make test-d3d12v` (15 PASS) pass on this build. RT fps at the bamboo spot: next section.
- Ghost of Tsushima's fog blocks: not retested; this wait only follows DispatchRays, so it can help only if GoT uses that.

### Level start (bamboo spot): RT is as slow as PT, with ~2,000 extra indirect dispatches (17:10)

- vkcount tells the modes apart: 5 trace-rays and ~660-680k groups per frame = PT; 2-3 and ~520-590k = RT.
- At the start position: RT 40 fps (run l, 10 s) and 42 (run h, 10 s); PT 41.2 (run m, 20 s). Windows 60 / 58.
- At the lake: RT 59-60, PT 56-59.
- Start position ~2,480 dispatch-indirect and ~3,080 compute pipeline binds per frame, lake ~390-460 and ~910-980; the other
  counts (barriers, passes, kgroups) are close. Lead, not measured: the cost of those ~2,000 indirect dispatches.

### The three speed switches were missing from today's runs (17:15)

- Runs h-m lacked `BEER_BD12_SAMPLER_SETS=1 BEER_BD12_RS_HEAP_TLAS=1 BEER_BD12_MQ_LANES=0,0`. Run n has them.
- PT, level start: 41.2 -> 44-46 fps (user reads 46; Windows 58), GPU 97 %, 189 W. RT with them owed (12-25: 45.5).
- The lead above is wrong: a bare indirect dispatch costs 0.06 us (`dispbench_ind`, 0 groups), 2,000 = 0.12 ms. Dynamic
  sampler indexing costs 0.63 us per dispatch in `hotbench` (samp.spv), fixed 0.05 us.
- `make test-bd12-rt` (all switches) and `make test-d3d12v` (15 PASS) pass with them.

### RT with the three switches, and the GPU breakdown (17:15-17:25)

- Run n, bamboo spot, RT: 44-45 fps (PT 44-46), 3 trace-rays per frame. Same shortfall in both modes: 5-6 ms per frame.
- Run o, RT, `BEER_BD12_GPU_PROF=runs` (37 fps with it; 22.5 ms measured per frame, 591 frames), ms / operations per frame:
  dispatch-indirect 9.95 / 2,508; dispatch 3.10 / 604; DLSS (cuda) 3.06 / 42; AS builds 2.50 / 228; draws 3.3 / 1,490;
  copies 0.45 / 143; clears 0.20 / 47.
- Largest single shaders: cs 8e94704ad8438c25 1.5 ms (4 x 376 us; 384 NonUniform decorations in its SPIR-V);
  cs b67f3f3244c4a20b 1.13 ms (1,844 x 0.61 us; 5.5 ms on 12-10 before SAMPLER_SETS); cs d0a763ca8286092d 0.51 ms.
- Limits: the timer slows the frame and makes work wait in turn (AS builds were 0.82 ms per frame on 12-13); DispatchRays has
  no timestamp of its own, so its time is inside the operation before it. No Windows breakdown to compare with.

### Offline follow-up on the breakdown (17:25-17:40)

- cs 8e94704ad8438c25: correction, no NonUniform decorations; the matches were 378 OpGroupNonUniformShuffle over three lane
  indices, passed through from the game's shader. Nothing to gain in the translation. Start-up cost 55 ns.
- cs b67f3f3244c4a20b: indirect with 0 groups 93-97 ns (`hotbench`), so 1,844 = ~0.17 ms of its 1.13 ms; the rest is work.
- AS builds: the per-operation timers turn off Beer's build batching, so 2.5 ms is inflated.
- `hotbench` with 1 group of that shader (made-up data) hung its channel (Xid 109, 17:26, that process only): 0 groups only.
- Clue: 189 W against 216 W on Windows at the same busy figure. Lake trace (run j): 238 of 550 barrier calls follow another
  barrier directly (upper limit: the trace omits copies and clears); 102 are aliasing only (full drains). `barrierbench`: 1.2 us
  per barrier, 2.8 us with DRAW_INDIRECT/ALL_COMMANDS. RE9 gained nothing without aliasing barriers, so measure in game.
- New control command `gfx_wait_opts` (`defer` 0/1, `alias` 0/1/2) for a live A/B; DispatchRays now has its own timestamp.

### Live A/B of the waits: no gain (run p, 17:38-17:41, RT, bamboo spot, five switches)

- Order now/merge/light/both and back, ~3 s of samples each: now 44.9, merged barrier calls 45.1, narrow aliasing 44.8, both
  44.5 fps. Drift within the run (43.3 -> 46.3) is larger than any difference. Merging removes only ~130 of 1,194 calls.
  Pictures the same. Both stay off. Not the gap.
- Fog fix (`gfx_rt_sync` 1 vs 0), three pairs: 45.1 vs 44.8 fps, so no measurable cost.
- GPU: P0, 2,685 MHz, memory at its maximum 10,501 MHz, 188-197 W of 285 W, 69-71 C, no throttle reason, PCIe gen4 x16.
- Next to examine: overlap of the compute queue's work with graphics. With MQ_LANES=0,0 nothing overlaps; separate lanes
  were slower on 12-13 because of the ~70 us cross-queue waits. Untested as the explanation of 190 W vs 216 W.

### Async compute never ran beside graphics (17:41-17:47): cause found, opt-in fix

- All of Beer's Vulkan queues come from family 0 (graphics). On NVIDIA these take turns. `dispbench/asyncbench` (drawing 17.5 ms,
  compute 3.6 ms): one queue 21.1, second graphics-family queue 21.6, compute-only family (2) 17.6 ms; light drawing 9.7 /
  10.2 / 6.2 ms. So Beer's separate lanes could only cost time, which fits every earlier multi-queue result.
- PBZ puts 371 of ~501 direct dispatches on its D3D12 compute queue (lake trace, run j). At least ~2 ms per frame of the timed
  shaders at the bamboo spot are compute-queue only (top 45 entries of run o).
- `BEER_BD12_ASYNC_COMPUTE=1` (default off): queue 1 from the compute-only family; compute allocators use its command pools;
  buffers and images are created for concurrent use; barriers on compute lists drop graphics stages (`compute_sync`). It
  overrides the compute part of MQ_LANES; copy lists never use lane 1.
- Tests: `make test-d3d12v` (15) and `make test-bd12-rt` pass with it on and off; the m1, m2, m3 and rt tests also pass when run
  wholly on the compute queue, and the Vulkan validation layer reports nothing for them. A deliberate wrong-pool submission (to
  prove the layer was active) was reported, and caused one Xid 13 at 17:46:24 in that test process. In-game check owed.

### Queue model as in vkd3d-proton, and in-game results (17:54-18:17)

- Added `BEER_BD12_ASYNC_COPY=1` (default off): D3D12 copy queues on the transfer-only family (1 on NVIDIA). Allocators, barriers,
  sharing, submit barriers and timestamps now follow the list's family; VK_KHR_maintenance10 is enabled for depth copies outside
  the graphics family. Unlike vkd3d-proton (up to 4 queues per family) Beer keeps one queue per kind: extra graphics queues
  never overlapped in asyncbench. There is no fallback for drivers without maintenance10.
- New test `bd12_copyq_test.c` (copy -> compute -> graphics, in `make test-d3d12v`, now 17 PASS): passes in all four switch
  combinations with no validation messages.
- Waits for fence value 0 are now skipped (always on). PBZ puts one before most lists. No measurable gain.
- `BEER_BD12_TIMELINE=1` or control command `gfx_timeline {"on":1}` then `{"path":...}`: GPU start/end of every submission.
- PBZ, RT, bamboo spot, ~50 s after loading, no phone stream: queues off 43.5 fps (sd 1.4, run t), both on 44.0 (sd 0.25, run u).
  Run q (compute only, older build) gave 46.8, run p (off) 45.0. Launches differ by ~2-3 fps, so no gain is shown.
- Timeline: compute overlaps drawing 5.1 ms per frame, but the frame stays ~22.7 ms: both slow down on the same shader cores.
  Drawing also waits ~2.1 ms once per frame for a compute pass (the game's own fence). Submission boundaries cost ~0.8 ms.
- Picture correct in RT standing and turning (compute queue only) and standing (both). Not checked: PT, lake, other games.
- Runs r and s had a phone streaming the picture (NVENC): not comparable.

### PBZ loading times (18:20-18:42)

- Per-second CPU and disk record of a load: Continue to playing took ~22 s, of which 10 s were ~18 cores at full load with almost
  no disk reads. That was the NVIDIA compiler: 210-250 of ~410 ray tracing libraries rebuilt (188-237 s summed over threads).
- Cause: with `BEER_BD12_RT_LIBRARIES=1` the translator numbered ray tracing registers first come first served, and the game
  compiles on many threads. Of 519 shaders compared across two launches 498 differed, in the binding number for those inspected.
- Fix: numbers kept in `BEER_CACHE_DIR/rtregisters-<program>.txt` (`rt_register_slot`). Next launch with a saved cache: 1 library
  rebuilt instead of 210, load ~13 s. Affects only the opt-in RT_LIBRARIES / STABLE_CODE / HANDLE_REPLAY modes.
- The RT pipeline cache file (782 MB) was rewritten 2-3 times per run even when unchanged. An unchanged size is now not saved, and
  a big cache is saved less often during a long burst (1 s per 4 MB). It still holds dead variants from before the fix.
- Ruled out as the main cost: many small shader files on ntfs-3g (~260 us per file cold, ~2 s per launch at most).
- `BEER_BD12_PIPELINE_CACHE_NULL=1`: same load time in PBZ, left off.
- Open: what makes the game show its long "Compiling Shaders" screen (runs q and n1; n1 found 2,153 of 2,332 RT libraries in the
  cache). Loading in other games not measured yet. `BEER_BD12_RT_LIB_LOG=1` logs every library with its hash and cache hit.

### RE8 save load: ~4.0 s -> ~2.3 s with two opt-in switches (2026-12-26, 21:12-21:27)

Self-driven runs (`/mnt/hdd2/beer-tools/scripts/re8load.sh <tag> VAR=...`; data in `/mnt/hdd2/beer-trace/re8-load-1226`), user's settings
(RT on, ImageQualityRate 1.3), always with `BEER_BD12_HEAP_CLAMP_BUFFERS=1`. Time from "Yes" to the "Continue" prompt is read from
screenshots ~0.6 s apart; "span" = first to last of the 14,669 pipelines created in the load.

| run | driver time, 4 threads summed | span | prompt visible by |
|---|---|---|---|
| default (a1, c1, g2) | 8.9 / 9.3 / 8.2 s | 3.6 / 3.7 / 3.5 s | 4.0 s (a1, c1) |
| PIPELINE_CACHE_NULL=1 (n1, n2, s1) | 0.85 / 0.84 / 0.81 s | 3.2 / 3.1 / 3.2 s | 3.9 / 3.4 s (n1, n2) |
| ASYNC_COPY=1 (o1) | 8.9 s | 3.0 s | 2.8 s |
| both (q2, q3, g1) | 0.84 / 0.85 / 0.85 s | 1.7 / 1.7 / 1.7 s | 2.3 s (q2, q3) |

- Two causes in series: NVIDIA rebuilds pipelines when a VkPipelineCache object is passed (mostly 3-4.5 ms each; the 2026-12-16 note
  counted only >5 ms and wrongly ruled pipelines out), and with that gone the load stalls in ~0.75 s gaps that disappear when copy
  lists run on the transfer-only family. Inferred from the A/B, not traced: uploads wait behind drawing on the shared family.
- Start-up compiles 15.5 -> 1.5 s summed, but the title still appears at ~25 s (logo videos).
- In game, same picture; ~149 fps with both vs 142-146 without (one run each, treat as equal). No Xid in any of these runs.
- The user's own 21:10 launch hung (Xid 109, 36 s in) without HEAP_CLAMP_BUFFERS: ImageQualityRate=1.3 + RT, the known trigger.
- Not tested: longer play, other games, RT off. No Proton or Windows timing taken here.

### Defaults changed (2026-12-26 evening, user: "if it's a proper generic fix, make it default")

- `BEER_BD12_ASYNC_COPY`: now on by default on NVIDIA drivers with VK_KHR_maintenance10 (`copy_queue_default`, vulkan_context.c); 0 = off,
  1 = force. Other vendors stay opt-in (untested).
- `BEER_BD12_HEAP_CLAMP_BUFFERS`: tried as a default for about 15 minutes and REVERTED, opt-in again (=1, per game: RE8). The code is valid
  (3,000 random cached shaders, 2,736 patched, all pass spirv-val) but PBZ then showed bare ground after a load and still lacked bushes, the
  bridge and the player character a minute later. Pipeline log after Continue: 132 s of driver time, 231 builds >100 ms, slowest 24.5 s
  (f1, fifth launch with this code) vs 8.5 s, none >100 ms (f0, =0; its launch showed the 3-minute compile screen first).
  Not known: why the driver compiles the clamped code so slowly, and why it is not served from its cache on later launches.
- PBZ fps from tonight's incomplete scenes (p1-p5, f1: 50-60 fps) are invalid. Complete scene: 42-43 fps (f0, copy queue on).
  Check a picture for missing meshes before trusting any PBZ number.
- `BEER_BD12_PIPELINE_CACHE_NULL` stays OFF by default: earlier measurement in bd12_device.c, RE9 ~70 -> ~60 fps with it. Idea for a generic
  version: no cache object for the first build of a pipeline, cache object for repeats. Not written.
- Suites: d3d12v 18 PASS (copy queue default / 0 / both queues), bd12-rt 1 PASS, d3d12 exit 0. test-d3d11 and test-renderer do not link
  (missing loader-only symbols, no relation to this change).
- RE8, no switches (d1, while the clamp was still a default): no hang at 1.3x + RT, load span 3.0 s (was 3.5-3.7), 141-149 fps.

### Copy queue default: no fps cost in PBZ (2026-12-27, six launches, order 1 0 0 1 1 0)

`beer-tools/scripts/copyab.sh`, bamboo spot, RT, last 9 windows of 120 frames, same loader (605ba3f5c47ef830), all six pictures complete:
`BEER_BD12_ASYNC_COPY=1` 45.8 / 44.5 / 44.4 fps (mean 44.9), `=0` 46.3 / 42.2 / 42.9 (mean 43.8). Spread inside each side (1.4 and 4.1)
is larger than the difference: no cost, no proven gain. The default stays on.
- Launch 6 (copy off) showed "Compiling Shaders" for ~10 min; the other five did not. Trigger still unknown.
- Frame time sits at two levels, ~21.6 and ~23.7 ms, and run 3 switched between them mid-run with a still camera. Unexplained lead.

### PBZ two frame-time levels: not the card, probably the desktop (2026-12-28, three launches)

`beer-tools/scripts/twospeed.sh` + `twospeed_join.py` (GPU state every 0.5 s, per-process GPU and CPU use), data in
`/mnt/hdd2/beer-trace/pbz-twospeed-1228`, loader 840fc9bdf5d933da, bamboo spot, RT. Median 45.7 / 45.9 / 45.6 fps; no Xid.
- Only run 3 had slow stretches (20:49:25-20:49:53 and 20:50:35-20:50:41, 40.6-44.3 fps). Clocks (2685/10501 MHz), temperature (69 C) and
  limit flags (none) were the same as in the fast windows, so clocks, power and heat are ruled out.
- Over 89 windows frame time correlates with CPU use of browser/VS Code (r = 0.52, permutation p < 0.001), not with gnome-shell or the game.
  Correlation only: some slow windows had little app CPU, some busy ones were fast. Controlled on/off test owed. Yesterday's 42-43 fps runs
  have no such record, so their cause is not known.
- It does not explain the gap: undisturbed is ~46 fps against Windows' 60.
- Launches 1 and 2 were stopped by the low-memory guard (free < 1024 MB; the game alone held 9.2-9.4 GB of its scope): launch 1 paused after
  ~45 s in the scene, launch 2 during the load until it was continued. Check MEMGUARD lines before reading any "froze" or fps result.

## 2026-12-29 Lead, not tested: `VK_EXT_descriptor_heap` on NVIDIA

No measurement yet. The idea: bind D3D12 heaps through the Vulkan feature made for them, in case part of the gap to Windows is in how
descriptors are reached.

**What we have.** The PC's driver (610.57.04, Vulkan 1.4.341) offers `VK_EXT_descriptor_heap` revision 1. Beer has no code for it: heaps are
descriptor buffers with mutable descriptors (`bd12_heapdb.c`), so this would replace a newer path than classic descriptor sets.

**Why it may help**
- ComputerBase, 2026-12-01, 19 games under Proton (geometric means, 1440p and 4K): RX 9070 XT, Windows ahead by 0-1% without ray tracing and
  5-7% with it; RTX 5070 Ti, Windows ahead by 15-20% and 13-17%. The article names no cause. The same Proton on both cards points at
  NVIDIA's driver or how the translation layer uses it.
- Beer's gaps on this card are of that order: RE8 ~148 vs 182 fps, PBZ with RT ~45 vs 60 (separate runs, rough).
- vkd3d-proton has merged support, and DXVK 3.0 reportedly uses it by default on NVIDIA (driver 595.84 or newer) to reduce a GPU-side cost.
- Binding has cost us before: dynamic sampler indices, ~2.4 us per dispatch (2026-12-11).

**Why it may not**
- Buffer access is ruled out: all five ways within 3% (2026-12-13, classic sets).
- The sampler cost already has a workaround (`BEER_BD12_SAMPLER_SETS=1`), which gave PBZ its gain and RE8 none.
- Reports elsewhere conflict: some gains, one lower fps on a 4090 laptop, and driver bugs. No controlled Linux/Windows numbers found.

**Test before any work in Beer** (extend `hotbench` / `bindbench` in `/mnt/hdd2/beer-tools/dispbench`): the same shaders through classic sets,
descriptor buffers and descriptor heap, measuring
1. texture reads with a dynamic heap index (never measured, the main question),
2. sampler heap access with a dynamic index: does the ~2.4 us per dispatch go away without the table-set workaround?
3. launch cost per dispatch and per draw, and the cost of changing root constants between them.

If the heap path is not clearly faster in 1-3, stop here. If it is: opt-in switch, both translators (dxil-spirv, BSC), then A/B in PBZ and RE8
with pictures checked.

**Wider question (the user's view: drivers hold back Linux and Android).** To be looked at later. So far both kinds of cause are on record:
driver side, the sampler cost above and, on phones, hangs with Adreno's own driver that Turnip does not have, and no BC textures on Mali;
Beer side, SIFU 51 -> ~250 fps and RDR2 DX12 31 -> 58 on an unchanged driver.

Sources: computerbase.de "Linux vs. Windows 11 im Test" (2026-12-01); phoronix.com "VKD3D-Proton Merges Vulkan Descriptor Heap Support";
gamingonlinux.com on DXVK 3.0 (2026-06); github.com/recompdev/tequila issue 250. All but the first read as search summaries only.

## 2026-12-29 Descriptor heap bench: not the gap to Windows

Answers the "2026-12-29 Lead" above. `/mnt/hdd2/beer-tools/dispbench/heapbench` (heapbench..4.c): the same SPIR-V through classic sets,
descriptor buffers (Beer's mutable layout) and `VK_EXT_descriptor_heap` (shader bindings mapped onto the heap at pipeline creation, so no new
SPIR-V is needed). Driver 610.57.04, texture values checked, 0 wrong, no Xid. Medians, ns per dispatch or draw:

| case | descriptor buffer | heap, output by address | heap, storage buffer from the heap |
|---|---|---|---|
| empty dispatches back to back | 240 | 33-46 | 600 |
| 1 group, barrier after each | 1,220-1,250 | 1,075-1,085 | 1,135 |
| 256 groups, barrier after each | 2,400-2,670 | 2,350-2,380 | 2,410 |
| draws, constants change | 19 | 18 | 18 |

(sampler-heap rows; an embedded static sampler on the heap path also costs ~600 back to back.)
- Texture reads cost the same all three ways (1M threads, 16 reads each, index per thread: 1.965 / 1.952 ms), although a descriptor-buffer image
  is 4 bytes and a heap image 32.
- Upper bound for PBZ: ~3,100 dispatches x 0.1-0.2 us = 0.3-0.6 ms of a 21.8 ms frame, about 1 fps; can turn into a loss with storage buffers.
  Decision: do not port now. Not covered: ray tracing shaders, real game shaders, uniform buffers through the heap.
- The 2026-12-11 sampler cost still exists (`hotbench samp.spv` 1.4-1.6 us vs ~0.1) but heapbench's descriptor-buffer shader does not
  trigger it; why the two differ is not known. SAMPLER_SETS stays needed.

**Side finding: memory traffic on the PC slows GPU launches.** Same GPU clock (2,700 MHz) and PCIe gen4 x16. Round 3, the only one without another
session compiling: empty dispatches 241 ns idle, 246 with 6 arithmetic threads, 975 with 6 memory-copy threads (heap path 608 / 610 / 2,847).
With a barrier after each dispatch the descriptor-buffer path hardly changes (1,249 / 1,244 / 1,316). So the GPU waits for something in system
RAM per launch, presumably the command stream. Possible cause of PBZ's slow stretches when the desktop is busy (2026-12-28); not shown in
game. Do not run these benches, or fps A/Bs, while something compiles.

## 2026-12-29 PBZ: BSC against dxil-spirv for all shaders (six launches, order d b b d d b)

RT, bamboo spot, still camera, the five PBZ switches, one frozen build (7684955616791011). Mean of the last 20 fps windows (~54 s) per launch:

| | fps per launch | mean | live pipelines |
|---|---|---|---|
| dxil-spirv | 43.5, 44.2, 42.9 | 43.5 | 8,477-8,990 |
| BSC | 44.6, 44.7, 47.0 | 45.4 | 2,082-2,818 |

- All six pictures complete, 0 Xid, no memory-guard pause. In the last run five BSC shaders or groups fell back to dxil-spirv (UAV counters in
  three RT shaders, 2D compute derivatives, DXIL op 165).
- **Not a clean comparison:** BSC had its own new cache folder, dxil-spirv the user's old one (RT pipeline cache 828 MB against 42-113 MB) and
  3-4 times as many live pipelines. The gain may come from that instead of the shader code. Also, dxil-spirv reached 45.6-45.9 (medians) on 12-28.
- Control owed: dxil-spirv with a new cache folder of its own. If that is as fast, the old cache / pipeline count is the lead, not BSC.
- The unmeasured cache-filling launch (empty cache) still lacked the player character and bushes ~150 s after the load: its 46-48 fps is invalid.
- The third BSC launch showed the long "Compiling Shaders" screen (menu after 511 s, 41 s in the others); trigger still unknown.
- One other session's memory-ballast test overlapped the last ~15 s of the first dxil-spirv run; its fps did not change.
- `/mnt/hdd2/beer-tools/scripts/bscab.sh` + `bscab_sum.py`; data and frozen build in `/mnt/hdd2/beer-trace/pbz-bsc-1229`.

## 2026-12-29 RE8, Proton 11 against Beer: reference run (in progress)

- User's Proton run at the save view (654-665 dispatches, 874k groups per frame, 1.3x, RT on, vkcount and MangoHud loaded): 50 windows, median
  158.6 fps, mostly 156-160 by eye; 250 W, 2,685 MHz, 99% busy. Beer at this view in recent runs: 140-149 fps. So ~0.5-0.8 ms per frame is Beer's own.
- vkcount extended (`/mnt/hdd2/beer-tools/vkcount`): `BEER_VKCOUNT_TS=2`, or `~/.cache/vkcount-ts` containing `2`, stamps every pass and every
  barrier outside passes and writes them in order with running dispatch/draw counts to `~/.cache/vkcount-<pid>.seq` (one frame in eight), so
  the two frames can be lined up. Remove `~/.cache/vkcount-ts` afterwards. Next: one Proton run, then Beer with the same tool.
- **Proton hung too:** 18:53:23, Xid 109 CTX SWITCH TIMEOUT in Proton's re8.exe (the run above, 1.3x + RT, about 5 minutes in, as the user
  restarted/reloaded; frame counts were changing from the save view). Same Xid and settings as Beer's RE8 hang, so that hang is probably the game's stray buffer index
  rather than Beer's fault; the shader was not identified under Proton. Only the old counting layer was loaded, no timestamps.

### RE8 frame lined up step by step: Beer's 0.6 ms located (2026-12-29, 18:55-19:02)

Save view, 1.3x + RT, vkcount level 2 (stamps at every pass and every barrier outside passes) in both. Proton 11: ~161 fps. Beer
(HEAP_CLAMP_BUFFERS=1, frozen loader 7684955616791011): 149 fps at best (145-149) in two runs. Medians over 334-366 identical frames; Beer's
main block repeats within 0.01 ms between its runs. Data `/mnt/hdd2/beer-trace/re8-cmp-1229`, scripts `vkcount/seqcmp.py`, `seqalign.py`.

| command buffer | Proton ms | Beer ms |
|---|---|---|
| culling + small dispatches | 0.70 | 0.56 |
| depth / first G-buffer | 0.79 | 0.93 |
| main | 4.44 | 5.04 |

Main block, where the difference sits (ms, Proton -> Beer):

| step | Proton | Beer | note |
|---|---|---|---|
| two depth-stencil copies | 0.090, 0.083 | 0.168, 0.153 | Beer copies depth and stencil separately; DS_COPY_MERGE=1 exists |
| four 2048x2048 shadow passes | 0.009, 0.034, 0.010, 0.010 | 0.052, 0.062, 0.050, 0.050 | exactly one more draw per pass in Beer; Beer issues no draws of its own |
| second compute step after the deferred passes (32,535 groups) | 0.040 | 0.184 | same group count; shader not identified |
| full-screen draw into 1 target + depth, then 2 targets | 0.327, 0.058 | 0.432, 0.076 | same draw count |
| G-buffer (4 targets + depth) | 0.450 | 0.487 | 459 against 463 draws |
| clears before the shadows | 0.194 (compute, 219k groups) | 0.116 | Beer cheaper |

- Everything else matches within ~0.03 ms per step, bloom chain included. So the gap is a few specific steps, not a general cost per operation.
- The depth-only pass in the second block is slower too (0.365 -> 0.403). Full-screen work with depth being ~10-30% dearer fits lost depth or
  colour compression (images are MUTABLE_FORMAT without a format list); guess, to be tested with IMAGE_FORMATS=1 per step.
- Next: per-step timing with DS_COPY_MERGE=1 and IMAGE_FORMATS=1; identify the extra shadow draw and the slow compute shader from a frame trace.

**Four more Beer runs (19:04-19:11, 0 Xid):**
- `BEER_BD12_DS_COPY_MERGE=1`: both depth copies drop to about Proton's level; main block 5.04 -> 4.89 ms, 149 -> 152.5 fps. Confirmed per step.
- `BEER_BD12_IMAGE_FORMATS=1`: no step changes (153 with both). The compression guess for the full-screen draws is wrong.
- Trace: the slow compute step is 1b7cad8aebb74bbf (5 texel fetches, image writes, no buffers, so the buffer clamp does not touch it). The extra
  draw at the start of each shadow pass is not an indirect or indexed draw (plain draws were not traced).
- Two leads, not yet run in the game: (1) Beer answers DepthBoundsTestSupported = 0, vkd3d-proton 1; `BEER_BD12_DEPTH_BOUNDS=1` was judged by
  noisy total fps on 12-08. (2) vkd3d-proton clears UAV images with a compute shader (its clear step has 195k more groups, 0.19 ms), Beer with
  vkCmdClearColorImage (~0.01 ms); a fast clear may make later storage writes dearer (guess).
- Test copy `/mnt/hdd2/beer-trace/re8-cmp-1229/beer-trace-build` (main folder untouched): `BEER_BD12_UAV_CLEAR_CS=1` (compute clear, 2D images),
  plain draws, targets and UAV clears in the frame trace, `bd12_clear_test.c`. Suite 18 PASS off and on; clear test 5 formats right, no
  validation messages. Runner: `beer-tools/scripts/re8step.sh`.

**Five more Beer runs with the test copy (19:15-19:23, 0 Xid; all with DS_COPY_MERGE=1):**
- `BEER_BD12_DEPTH_BOUNDS=1`: RE8 creates depth-bounds pipelines, but the slow full-screen draw stays 0.431 ms (Proton 0.327). ~153.4 fps against
  152.5, one run: not a proven gain.
- `BEER_BD12_UAV_CLEAR_CS=1`: ~151.6 fps, 1-2 fps slower. Dropped; it exists only in the test copy.
- Without the timing tool: ~155 fps, so level-2 timing costs about 2-3 fps.
- Frame trace (trace3.log): the extra draw in each of the four 2048x2048 shadow passes is a game DrawInstanced(3), pipeline 22fe94caab24bdba,
  depth target only. It costs ~0.045 ms per pass, ~0.18 ms per frame. Proton's passes lack it, and the vkd3d-proton source has nothing that
  would replace such a draw, so the game itself takes another path. pass-clears is 7 per frame in both.
- Lead: RE8 loads `C:\Windows\System32\nvapi64.dll` by full path; Beer answers "does not resolve" although it implements NVAPI. Proton 11 puts
  the file there unless the title is on its disable list. Whether NVAPI causes the extra draw is NOT shown yet.
- Test copy: `BEER_NVAPI_SYSTEM32=1` makes that path load Beer's NVAPI (checked with a small exe: load, query, init OK; off = fails as before).

**NVAPI found (19:29-19:32, 2 runs, 0 Xid, DS_COPY_MERGE=1 + BEER_NVAPI_SYSTEM32=1):** cause confirmed. The four extra shadow draws are gone in
the timing and in the trace; shadow passes match Proton. Main block 4.86 -> 4.71 ms (Proton 4.44). ~155 fps with the timing tool (152.5 before),
~156.5 without it (155 before). Same picture. The game asks for four NVAPI entries Beer lacks (0xAD298D3F, 0x593E8644, 0x351DA224, 0x33C7358C).
`BEER_NVAPI_SYSTEM32=1` is now in the main loader.c too, default off (exe check: off fails, on loads; logical-GPU self test PASS).
- Left against Proton: lighting shader 406e5ebc4c038a3a 0.427 vs 0.327 ms, 966e7a0718ea2361 0.077 vs 0.058, compute step after 1b7cad8a 0.15,
  another full-screen draw 0.100 vs 0.078, G-buffer 0.498 vs 0.450.
- Next lead: Proton pushes ~571 descriptors per frame (root CBVs as uniform buffers), Beer 0 (raw addresses). `BEER_BD12_CBV_PUSH=1` does the
  same; its "no gain" verdict came from PBZ, no RE8 measurement is on record. It changes every pipeline, so the first run only warms the cache.

**Both fixes made the default on 2026-12-29** (user: valid improvements should not sit behind a switch):
- Depth+stencil in one copy: default on, `BEER_BD12_DS_COPY_MERGE=0` turns it off. Readback test: depth and stencil exact in both modes, no
  validation messages.
- nvapi64.dll by its System32 path: default on when an NVIDIA driver is installed (/proc/driver/nvidia/version), `BEER_NVAPI_SYSTEM32=0` turns
  it off, `BEER_NO_NVAPI=1` still hides NVAPI entirely. Other games not played with it yet.

**`BEER_BD12_CBV_PUSH=1` in RE8 (19:37-19:45, new default build, 0 Xid): a real gain.** Root CBVs as pushed uniform buffers, as vkd3d-proton.
- Main block 4.70 -> 4.58 ms per whole frame (Proton 4.44). The first figure given, 4.45, was a sum of per-step medians and hid a moving stall. Lighting draw 0.427 -> 0.395 (Proton 0.327), the 73k-group compute step
  0.293 -> 0.152 (Proton 0.142), the 36k-group step 0.384 -> 0.341 (0.410), a full-screen draw 0.100 -> 0.080 (0.078). 529 pushes per frame (Proton 571).
- fps: ~157.5 with the timing tool (155 before), 159-159.5 without it (~156.5 before). Proton ~161 with the tool, not measured without.
- The earlier "no gain" verdict came from PBZ, where two cold runs also ended early (0xFFFF7001, cause unknown). Still opt-in: it changes every
  root-signature pipeline, so each game recompiles once. Owed: PBZ again, Pragmata, one more RE8 pair.
- The automatic save loading failed in these runs: loadrec.py only knows an executable named `loader`, the frozen copy was `loader-main`. The save
  view was reached anyway (650.5 dispatches per frame, same step list as before).

**Where the rest of the RE8 gap is (offline, 19:50): a second-queue stall.** Sums of per-step medians mislead; use whole-buffer medians.
- Each frame has stalls of ~0.145 ms that land in whichever step is running. Beer: mean 1.93 per frame, at ~1.0 ms and at ~3.5 or ~4.5 ms after the
  frame's first list. Proton: 1.16, nearly all at ~1.0-1.5 ms.
- They match when RE8's other queues run: the copy list at ~1.1 ms (Beer) / 0.7 (Proton), three compute lists at 3.37 or 4.36 ms (Beer) / 2.5 (Proton).
  All four lists are empty: no command in the trace, 0-3 us long. The match is by timing statistics (the tool records one frame in eight), so the
  game run below has to confirm it. Beer's compute queue sits in the graphics family; I assume vkd3d-proton uses the async compute family (not checked).
- The depth pass runs at two speeds (0.23 / 0.41 ms) in both; the total stays the same, so that is where a stall lands, not a gain to chase.
- Undisturbed steps still dearer in Beer: G-buffer +0.04, lighting +0.07 and +0.02. Cheaper: clears -0.07, the 36k-group step -0.07.
- **New, opt-in `BEER_BD12_SKIP_EMPTY=1`** (bd12_com.c queue_execute, bd12_com_list.c LIST_CUR_STATE): a list that recorded only state is not submitted.
  With `BEER_BD12_SIGNAL_CPU=1` the Signal after it needs no submission either. `bd12_empty_test.c`: 500 rounds over three queues pass in five
  switch combinations, no validation messages; suite 18 PASS with and without.
- RE8, 20:01 (`skipplain`, with CBV_PUSH): picture right, 0 Xid, fps not decided. The run ended while RE8 was still building pipelines (11,600 of
  ~25,000): median 158-160 in quiet windows, with 24 slow windows. The earlier cold run `cbvwarm` had the same hitches and gained ~2 fps once built.
  Settled reference without the skip: 159.3 (`cbvplain`). A settled run and a timed run are owed.
- 19:58 run `skip` is INVALID (dark, wrong picture): the loader copy sat in a folder without third_party/dxil-spirv, so the DXIL translator was
  missing. `re8step.sh` now refuses such a copy and reports runs whose pipelines had not finished building.
- **RE8 settled, 20:07-20:11: 159.3 -> 163.3 fps** (`skipwarm`, CBV_PUSH + SKIP_EMPTY + SIGNAL_CPU against `cbvplain`, 25,000 pipelines built in
  both, no slow window in the 85 s steady stretch). With the timing tool (`skipts`): ~161 (157.5 before), the same as Proton's ~161 with it.
  Stalls per frame in the view 1.01 -> 0.03 (Proton 0.31, same counting; the older 1.93 / 1.16 used another threshold), main block 4.58 -> 4.435 ms
  (Proton 4.439). So the stall came from the second-queue submissions. Pictures right, 0 Xid.
- Open: which of the two switches does it (SKIP_EMPTY alone not run; SIGNAL_CPU alone cost PBZ ~1.5 fps on 12-13, so it should not become a global
  default as it is), Proton's fps without the timing tool, other games.
- **SKIP_EMPTY alone, 20:17 (`skiponly`, with CBV_PUSH, no SIGNAL_CPU): 163.9 fps median (10th-90th percentile 162.3-164.2, best 164.5)**, no slow window, 0 Xid. The skip gives
  the whole gain; SIGNAL_CPU adds nothing here (163.2 with it) and stays off. Proton: 164 max (read by the user, no timing tool). Level.
- **The skip is now the default** (`BEER_BD12_SKIP_EMPTY=0` submits empty lists again); off with the GPU profiler and in list barrier mode. In-game
  only RE8 has run with it. `BEER_BD12_CBV_PUSH=1` is still opt-in and these numbers need it.
- Lighting draw 406e5ebc4c038a3a: 0.393 ms with CBV_PUSH, 0.396 in `skipts`, Proton 0.327, so root constant reads are not its cost. Next: how its target,
  depth and input images are created and bound.
- Lead for the lighting and G-buffer passes: with ASYNC_COPY (default) every Beer image is CONCURRENT over all families, copy family included;
  vkd3d-proton keeps render targets and depth to its image family list, or EXCLUSIVE when the driver guarantees implicit sharing (resource.c 1010-1055).
  Whether NVIDIA drops compression for it is not known. Test: `BEER_BD12_ASYNC_COPY=0` (all images EXCLUSIVE) with the step timing.
- **Image sharing ruled out, 20:31 (`nocopyq`, `BEER_BD12_ASYNC_COPY=0`, timed):** lighting 0.396 -> 0.396 ms and G-buffer +0.036 against Proton in both,
  so CONCURRENT images are not their cost. It was slower overall: 157.8 against 160.9 fps, main block 4.435 -> 4.746 ms, the extra time in three
  steps outside passes (+0.137, +0.129, +0.029). Keep ASYNC_COPY on.
- The Xid 109 at 20:30:23 was a different re8.exe, started through Steam (most likely the user's Proton session), 25 s before this run. None in Beer.
- Next to compare for these passes: depth and colour image layouts in the pass (Beer uses mostly GENERAL plus the depth layouts of bd12_image.c;
  vkd3d-proton picks per resource and picks GENERAL with unified_image_layouts), then the shading-rate attachment.
