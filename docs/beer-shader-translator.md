# Beer shader translator (BSC): experimental DXIL -> SPIR-V

Beer's own DXIL translator, an alternative to dxil-spirv. **Off by default.**

| `BEER_SHADER_TRANSLATOR` | Behaviour |
|---|---|
| unset / `off` | dxil-spirv only (unchanged) |
| `beer` | BSC first; any shader it cannot translate falls back to dxil-spirv (manager switch "Beer shader translator (experimental)") |
| `beer-strict` | BSC only; untranslatable shaders fail (shows the gaps) |

Debug variables:
- `BEER_BSC_LOG=1` logs every translated shader hash.
- `BEER_BSC_ONLY=<hex,hex,...>` and `BEER_BSC_SKIP=<...>` limit BSC to, or exclude, given shader hashes (for bisecting).

All of these are part of the disk-cache key. `BEER_DUMP_SHADERS=<dir>` now also writes `<hash>.rs.layout`, the root layout in text form.

The log prints `[BSC] shaders translated N, not translated M` with grouped reasons every 500 shaders, plus the first shader for each reason.

## Design

The goal is equal visual fidelity and performance. It does not try to match dxil-spirv byte for byte. It only has to honour Beer's root-layout ABI (BeerD3D12RootLayout: push block, MUTABLE heap set 0, split SSBO set 4, metadata set 3, samplers on sets 1 and 2).

- **I/O:** locations, components and SV_Target locations are chosen the same way as dxil-spirv. Mixed BSC/dxil-spirv pipelines link, and all 5217 RE8 VS/PS checked have identical Location/Component sets.
- **Robustness:** no explicit bounds checks; robustBufferAccess2 covers out-of-bounds access.
- **Precision:** `dx.precise` becomes NoContraction. Without it, mad is emitted as FMul+FAdd so the driver can fuse.
- **Interface:** the hook is `translate_rs()` in `graphics/d3d12/d3d12_shader_translator.c`, for non-mesh-linked shaders only. The float-controls and invariant-position post-passes still apply.

Sources are in `graphics/d3d12/bsc/`:

| File | Purpose |
|---|---|
| `bsc_bitcode.c` | LLVM bitstream reader |
| `bsc_ir.c` | module/IR model, LLVM 3.7 records |
| `bsc_dxil.c` | container, signatures, resources |
| `bsc_cfg.c` | structurizer |
| `bsc_spirv.c` | SPIR-V builder |
| `bsc_emit.c` | emitter |
| `bsc.c` | mode, filters, stats |
| `bsc_corpus.c` | offline test tool, not linked into the loader |

### Structurizer (bsc_cfg.c)

1. **Loops, innermost first.**
   - Multiple exits go through a dispatch block that switches on a selector phi.
   - Return blocks are cloned per exit edge.
   - Each loop gets a dedicated continue block and merge block, and its header is split into a phi-only header plus a body block.
2. **Selections, in RPO order.**
   - The merge is the immediate post-dominator in an acyclic graph, clamped to the enclosing construct's merge.
   - A claimed merge gets a new block in front of it.
   - Branches out of a construct are handled in one of three ways:
     - A break to an outer or post-dominating merge gets a **break-out dispatch**, which becomes this construct's merge.
     - A tail shared between arms (LLVM tail merging) gets a **hoisted dispatch**, which becomes the merge of the nearest enclosing construct that holds all of the tail's predecessors. All other selections are then redone; hoisted and break-out merges stay pinned.
3. **Final checks.** No new cycles; every construct edge is legal; and `verify_ssa` checks that every use is dominated by its definition.
   - Any failure means a clean refusal and a fallback, never invalid SPIR-V.
   - Hoists are capped at 64 and pinned merges at 256.

Debug: `BSC_CFG_TRACE=1` (corpus tool) prints each loop and selection step and the dispatches.

### Inline ray tracing (SM 6.5 RayQuery, 2026-12-06)

DXIL ops 178-212 and 214-215 map to `SPV_KHR_ray_query` (capability RayQueryKHR):
- `AllocateRayQuery` becomes a Function variable of OpTypeRayQueryKHR. Its constant ray flags are OR'd into TraceRayInline's.
- If the trace's flags can contain skip-triangles or skip-AABBs (0x300), the module also declares RayTraversalPrimitiveCullingKHR.
- D3D and Vulkan agree on ray flag bits, candidate types and committed status values, so these pass through unchanged.
- Matrix elements: D3D `[row][col]` of a 3x4 matrix is Vulkan's mat4x3 `[col][row]`.
- InstanceIndex maps to InstanceId; InstanceID maps to InstanceCustomIndex.
- TLAS:
  - a table range becomes a runtime array of OpTypeAccelerationStructureKHR at set 0, binding 0, aliasing the mutable heap (`accel_in_heap`, as dxil-spirv does);
  - a root SRV becomes `OpConvertUToAccelerationStructureKHR` on its GPU address.
- Constant tMin > tMax (2 RE8 shaders pass tMax = 0): Vulkan leaves this undefined; in D3D it produces no hit. BSC uses tMax = tMin, an empty interval. dxil-spirv passes the invalid interval through.

Offline, all 62 RE8 ray-query shaders translate and validate. Compared with dxil-spirv's modules, every one has the same ray-query instruction mix, and the trace flags, mask, tMin and tMax match apart from the deliberate tMax change.

## Offline corpus testing

Build the tool with `/mnt/hdd2/beer-trace/bsc-bisect/build.sh` (it writes to the scratchpad; edit the `S=` line). It needs SPIRV-Tools from `/mnt/hdd2/beer-tools/spirv/SPIRV-Tools/build`.

`bsc-corpus emit <dir|file>` translates each file and validates it with spirv-val (Vulkan 1.1), then groups the failure reasons. Each shader has a 10 s watchdog. It uses `<hash>.rs.layout` when present, otherwise a synthetic layout.

Options:
- `BSC_DUMP=<dir>` writes the SPIR-V.
- `BSC_VERBOSE=1` prints the validator messages.

### Results (2026-12-06)

| Corpus | Translated + valid | Invalid | Not translated (falls back) |
|---|---|---|---|
| `/mnt/hdd2/beer-trace/re8sh` (5238, SM 6.0, synthetic layouts) | 5217 | 0 | 21 |
| `/mnt/hdd2/beer-trace/re8sh2` (6010, current RE8 SM 6.x dump, real layouts) | 5665 | 0 | 345 |

The 345 shaders in re8sh2 that are not translated:
- 324 SV_ShadingRate (VRS)
- 13 GS/HS/DS stages
- 8 structurizer refusals

The full corpus runs in about 10 s.

## In-game status (RE8)

**The GPU hang is fixed (2026-12-06).**

Cause: shader `4490734bbcd325ee`, a compute shader run by indirect dispatch, has a 16-bit loop counter that starts at 0xFFFF and loops until `counter + 1 == 2`. That relies on 16-bit wraparound. BSC kept 16-bit integers in 32-bit registers without wrapping, so the loop ran about 4 billion times: Xid 109, CTX SWITCH TIMEOUT. The hang was intermittent because it depended on the game actually issuing that dispatch.

How it was found: `BEER_VK_CHECKPOINTS=1` on a run with every shader through BSC. The checkpoint dump names the stuck draw or dispatch, including the shader hash for compute. Use that before bisecting by hash.

The hash bisection was unreliable for two reasons:
- The hang is intermittent.
- The old `bisect_step.sh` reported a device-lost crash as "OK". It now reports crashes as HANG and early exits as EARLY-EXIT.

Fix, in `bsc_emit.c`: 8- and 16-bit integers stay zero-extended in 32-bit registers.
- add, sub, mul and shl are masked to the width.
- sdiv, srem, ashr, signed compares and IMax/IMin sign-extend their operands with BitFieldSExtract.
- Bit reverse, FirstbitHi/SHi and wave arithmetic on narrow integers are refused (fallback to dxil-spirv).

After the fix, RE8 with every possible shader through BSC (about 3959 translations) ran 2 of 2 times for 150 s with no hang. On the title screen:

| | FPS | Visuals |
|---|---|---|
| BSC | 184–187 | no differences seen against dxil-spirv |
| dxil-spirv | 183–186 | reference |

Same scene, screenshots compared.

The in-game BSC modules (`/mnt/hdd2/beer-trace/re8sh3`) match the offline corpus tool byte for byte, apart from the Invariant post-pass. So the in-game output is deterministic, with no thread race, and all of it validates.

### Ray query in-game, and a foliage bug (2026-12-06)

Test scene: RE8 gameplay (snowy path), with ray tracing on in config.ini.
- Two RT compute shaders dispatch here: `1746692719880f28` and `ca1ddb8fbcb8d57f`.
- The other 60 RT shaders get PSOs, but no dispatches in this scene. Ray-traced AO is off.

Runs with BSC on only the 62 RT shaders:
- 6 runs, about 12k–20k RT dispatches each; 5 were clean.
- One run (rt2, without checkpoints) hit Xid 109 during a burst of about 18k new graphics pipelines. It is unattributed: 3 later runs with `BEER_VK_CHECKPOINTS=1` and 2 without did not reproduce it. Baseline: 1 clean run.
- Visuals match dxil-spirv.

**Foliage bug, fixed (2026-12-06).** With every shader through BSC, snowy conifer foliage in this scene flickered and turned into flat white shapes.

How it was found: a bisect by stage, then by hash, comparing screenshot crops.
- Pixel shaders alone were clean; vertex shaders alone reproduced it.
- The culprit was `d51408baae78428f`, a position-only VS for foliage with wind animation, i.e. a depth-prepass VS.

Cause: BSC emitted DXIL `mad` as an unconstrained FMul+FAdd and let the driver decide whether to fuse.
- The driver fuses in some shaders and not in others.
- So the prepass VS and the main-pass VS computed slightly different positions, and the main pass's EQUAL depth test failed at random.

Fix: `mad` is always `GLSL.std.450 Fma`, matching dxil-spirv. With `precise`, it is FMul+FAdd with NoContraction.

After the fix, every shader through BSC renders the scene like dxil-spirv, stable across frames.

Two Xid 109 GPU hangs during this work are still unattributed:
- rt2, with BSC on only the RT shaders;
- vsh2, with BSC on only `d51408…`, before the fix.

The fixed `d51408…` did not hang in the run after the fix. A run of the full set did not hang either.

### Hang and performance work (2026-12-06, evening)

**The Xid 109 hang is not BSC's.** The dxil-spirv baseline hangs too (2 of 5 baseline runs). Every hang, with either translator, stops right after the 18,000th root-push graphics pipeline ("17980 of 18000"), during a pipeline-creation burst as the game streams in more of the scene.
- The detection message varies (`device lost during BD12 heap zero fill`, at submit, or the GPU watchdog).
- So does the Xid info code (0xdc00c, 0xec00c), so it can't tell hangs apart.
- `beer_vulkan_record_result` now dumps the GPU checkpoints on the first device loss wherever it surfaces. Before, the heap-zero-fill path printed none.
- The next run with `BEER_VK_CHECKPOINTS=1` that hangs will name the stuck operation.
- One hang (prof-bsc2) came early, during the first shader compile after a translator change, with `BEER_BD12_GPU_PROF` on. It is unattributed; 4 checkpoint runs after it were clean.

**Performance.** fps medians are noisy: dxil-spirv runs alone range 108.9–114.4 fps. Use `BEER_BD12_GPU_PROF=1 BEER_BD12_PROF=1` and compare the last 10 windows.
- In those reports, draw hashes are pipeline hashes, which differ per translator. Pair draws by kind and count per frame.
- Compute dispatch hashes are the DXIL hash and match directly.
- To map a pipeline to its shaders, use `BEER_BD12_PSO_LOG=1`; it prints `[PSOSHADERS]` lines.

Fixes, measured per draw or dispatch against dxil-spirv:

| Fix | What it was | Before | After | dxil-spirv |
|---|---|---|---|---|
| Vector raw-buffer loads | G-buffer PS `3232785f033e53c3` (VS `71e409a85d222177`, EQUAL depth, 66 draws per frame) did 85 scalar SSBO loads | 9.0 µs | 4.3 µs | 4.6 µs |
| Descriptors loaded once | gather-heavy compute `d23626b462dc5eb9` reloaded image and sampler descriptors at every use | 146.9 µs | 109.7 µs | 125.5 µs |

- **Vector raw-buffer loads.** When the address is provably 16- or 8-byte aligned (`known_align` walks add/sub/or/xor/and/mul/shl and constants), loads go through `uvec4`/`uvec2` views of the same set-4 binding.
- **Slot offset rule.** The SSBO slot's view offset is skipped when the D3D view alignment (raw 16; structured, the stride's lowest set bit) is a multiple of `ssbo_alignment`. This is dxil-spirv's rule; the offset is provably 0 then.
- **Descriptors loaded once.** Image and sampler descriptors now load once at `createHandle`. Depth-compare and atomic views still load at the point of use.
- **Correctness: `saturate`.** It was `FClamp`, undefined for NaN. It is now `NClamp`, which gives 0 for NaN as D3D does.

GPU time per frame in gameplay before the descriptor fix: BSC 11.48 ms against 11.22 ms for dxil-spirv, about +2%. The run after the descriptor fix stayed on the title screen (the first launch recompiles ~3900 shaders), so the new whole-frame number is not measured yet.

**RE8 parity, measured 2026-12-07.** Three runs of 200 s each: a BSC cache warm-up, then dxil-spirv, then BSC, with `BEER_BD12_FPS` and the GPU profiler on.

| | Steady-state median fps | GPU time per frame (summed) |
|---|---|---|
| BSC | 124.5 (p10 123.8) | 17.52 ms |
| dxil-spirv | 124.2 (p10 122.4) | 17.71 ms |

- Compute `d23626b462dc5eb9`: 116.4 µs per dispatch in both.
- Ray-query compute `1746692719880f28`: 181.5 vs 180.9 µs.

The list below is from before this measurement. In this run all three shaders are within noise.

Remaining known gaps:
- the ray-query compute `1746692719880f28`: 358.6 vs 337.6 µs per dispatch, +6%;
- compute `3d10379a895ac9`: 2.1 vs 2.0 µs × 315 per frame.

Next:
1. Re-measure gameplay GPU time per frame after the descriptor fix. Launch once first so the shader cache is warm.
2. Look at `1746…`. The reference uses Int16; BSC masks narrow ints.
3. Vectorize raw-buffer stores the same way.
4. Catch the 18k-pipeline hang with checkpoints.

### RE9 and Pragmata coverage survey (2026-12-07)

Dumped with dxil-spirv and `BEER_DUMP_SHADERS`, 300 s each with the game taken in-game:
- `/mnt/hdd2/beer-trace/re9sh`: 3174 shaders, all SM 6.6 (ps 1901, vs 657, cs 567, ms 46, hs/ds 3)
- `/mnt/hdd2/beer-trace/pragsh`: 1719 shaders, all SM 6.6 (ps 766, vs 305, cs 627, ms 20, gs 1)

BSC translates 0 of either today. What blocks it, by number of shaders affected (re9 / pragmata):

| Gap | RE9 | Pragmata | Notes |
|---|---|---|---|
| Native 16-bit types (`-enable-16bit-types`) | 2935 | 1627 | first refusal for ~93% of shaders; needs real half/int16 (Float16/Int16 + 16-bit storage) |
| SM 6.6 `createHandleFromBinding` + `annotateHandle` (216/217) | 3156 | 1696 | the SM 6.6 form of createHandle; the resource properties come from annotateHandle |
| SM 6.6 `createHandleFromHeap` (218, ResourceDescriptorHeap) | 1649 | 386 | direct heap indexing |
| Structurizer refusals (dispatch merges, dominance) | 190 | 71 | same classes as RE8 |
| SampleIndex (90) | 78 | 11 | MSAA |
| Mesh shaders (168/169/171/172) | 46 | 20 | |
| HS/DS/GS | 3 | 1 | |

No DXR library shaders were in the dumps. The `.rs` dump path covers root-signature shaders only.

Suggested order:
1. SM 6.6 handles (216/217/218). Mechanical, and needed by nearly every shader.
2. Native 16-bit. The big one; its semantics must be exact, see the 16-bit loop-counter lesson.
3. Structurizer refusals: demote to Function variables, tail duplication.
4. SampleIndex.
5. Mesh shaders.

### SM 6.6 support (2026-12-07)

- **SM 6.6 handles.** `createHandleFromBinding` (217) finds the resource by (class, space, lower register) and then works like `createHandle`. `createHandleFromHeap` (218) stays pending until its `annotateHandle` (216). The properties decode as in dxil-spirv:
  - kind = bits 0-7
  - UAV = bit 12, ROV = bit 13, globally coherent = bit 14, counter = bit 15
  - params = stride for structured buffers, otherwise component type
  The heap index addresses the same set-0 arrays directly, or set 4 plus set-3 metadata for raw buffers, with no table offset. Bound tables and heap handles share `heap_slot_handle()`.
- **NonUniform heap index.** It is decorated on a private `OpCopyObject`, because several handles can share one index value.
- **Native 16-bit.** The module flag (shader flags bit 23) is set on every shader built with `-enable-16bit-types`. BSC now refuses only shaders that actually hold a half/i16 value or a 16-bit signature element (`uses_16bit`). Most shaders hold none.
- **SV_ShadingRate.** VS/GS output becomes `PrimitiveShadingRateKHR`; PS input becomes `ShadingRateKHR`. D3D and Vulkan rate bits are the same encoding (dxil-spirv passes it through too).
- **getDimensions** queries the mip level or sample count only when the shader reads it.

Corpus, all valid:

| Corpus | Translated |
|---|---|
| re8sh2 | 5989 / 6010 |
| re9sh | 2678 / 3174 |
| pragsh | 1446 / 1719 |

Remaining gaps:

| Gap | RE9 | Pragmata |
|---|---|---|
| Real 16-bit use | 242 | 170 |
| Structurizer refusals | ~190 | ~70 |
| Mesh shaders | 46 | 20 |
| 64-bit atomics | 11 | 7 |

Spot check of 400 shaders per game against dxil-spirv:
- Image ops and descriptor bindings match.
- The only extra in BSC is a dead load of the set-3 raw-buffer metadata, emitted even when the offset is skipped. The driver removes it.

In game, with `BEER_VK_CHECKPOINTS=1` and the user in-game:
- **RE9** with BSC: 300 s, no hang, 2514 shaders translated. Menu and rainy street look right. 20 fps at 96-99% GPU; no dxil-spirv comparison taken yet.
- **Pragmata** with full BSC: one hang in two runs (Xid 109). The stuck operation was an indirect compute dispatch of `e2119808a171c0bb`, which BSC does not translate (real 16-bit, so it ran on dxil-spirv).
  - A dxil-spirv run and a compute-only BSC run did not hang (one run each), so the cause is unattributed.
  - Visuals look right.
  - fps looked lower with BSC (78-87 at 98% GPU), but the dxil-spirv shots (120 fps capped, 74% GPU) were in a different room. A same-spot A/B is needed.

### Native 16-bit, compute derivatives, SampleIndex (2026-12-07)

- **Native 16-bit.** When the module has the native 16-bit flag and the shader holds 16-bit values, `half` is a real f16 and `i16` a real u16 (Float16/Int16), as in dxil-spirv.
  - The 32-bit masking rules apply only to 8-bit values (and to 16-bit in non-native shaders).
  - Casts use FConvert/UConvert/SConvert.
  - Constants are real 16-bit (`c16`, `cft`, `cut`).
  - Stage I/O stays 32-bit (storageInputOutput16 is not enabled); `from_io`/`to_io` convert.
  - Resource results and image stores convert through `conv()`.
  - `CBufRet.f16/.i16` gives 8 halves per 16-byte row.
  - Raw-buffer 16-bit loads and stores go through a `uint16` view of the set-4 binding (StorageBuffer16BitAccess).
  - Derivatives on f16 are computed in f32.
  - IsNormal handles the f16 exponent.
  - Bit count, reverse and find-MSB/LSB on 16-bit are refused, since Vulkan requires 32-bit for them.
- **Compute derivatives.** Implicit-LOD sampling or derivatives in a compute shader get `SPV_NV_compute_shader_derivatives` with DerivativeGroupLinear, which is dxil-spirv's default; D3D quads of a 1D group are 4 consecutive threads. 2D-even groups are refused: dxil-spirv reshapes those, BSC doesn't.
- **SampleIndex (op 90)** loads the SampleId builtin.

Corpus, all valid:

| Corpus | Translated |
|---|---|
| re8sh2 | 5989 / 6010 |
| re9sh | 2921 / 3174 |
| pragsh | 1616 / 1719 |

All 412 modules that really use 16-bit values match dxil-spirv: same image ops, and the same number of 16-bit arithmetic results in every module. dxil-spirv additionally declares Int16 in 193 of them where BSC needs only Float16.

In game (BSC, `BEER_VK_CHECKPOINTS=1`, 300 s each, user in-game): RE9 (3178 translated in-game) and Pragmata (1398) both ran without a hang, and the screenshots look right.

Remaining gaps:

| Gap | RE9 | Pragmata |
|---|---|---|
| Structurizer refusals | ~190 | ~70 |
| Mesh shaders | 46 | 20 |
| 64-bit atomics | 11 | 7 |
| SV_Barycentrics | 3 | 3 |
| HS/DS/GS | a few | a few |

### 100% coverage of the RE8 / RE9 / Pragmata corpora (2026-12-08)

All four corpora translate completely, and every module validates:

| Corpus | Translated |
|---|---|
| re8sh2 | 6010 / 6010 |
| re8sh | 5238 / 5238 |
| re9sh | 3174 / 3174 |
| pragsh | 1719 / 1719 |

**Control flow**
- **SSA repair** (`repair_ssa`, Braun et al. on-demand SSA). Where restructuring put a join between a definition and a use, phis are added at the joins, with undef on paths that never ran the definition.
  - Ordinary values: through phis.
  - Multi-value results (ResRet, CBufRet): one phi per component. Ids handed out before the definition are filled by `set_multi`.
  - Handles, GEPs and pointer casts: re-created in the using block (rematerialization).
  - Ray-query objects: function-wide variables, created on first reference.
- **State-machine fallback** (`build_flat`). **Redesigned after the first in-game run.**
  - The first version carried every cross-block value through phis around the loop. That is quadratic: one RE9 module came out at 62 MB and drove the game to its memory cap.
  - SSA repair's recursion (up to 20000 frames) on a game thread's small stack is also the likely cause of a Pragmata `realloc(): invalid pointer` abort inside BSC.
  - Now (reg2mem): values used outside their DXIL block live in Function variables. They are stored after the definition and loaded in other blocks; the driver promotes them back to registers.
  - DXIL phis are copies on each edge (all loads, then all stores), plus a load at the start of the block.
  - Handles and pointers used elsewhere are re-created there, and their operands go to variables too.
  - Terminator operands are computed before the merge instruction, since they may need a load.
  - SSA repair is not used by the fallback. Its recursion cap is now 1500; if it is exceeded, the shader falls back.
  - Forcing the fallback on all 6010 RE8 shaders: all valid, largest module 297 KB.
- **Previously** (first version, kept for the record):  When the structurizer refuses a shader (or `BSC_CFG_FLAT=1`):
  - one loop over a switch on the current block number;
  - the DXIL entry block runs once before the loop, so handles it creates dominate everything;
  - DXIL phis become values carried around the loop; everything else goes through SSA repair.
  - It is always valid structured SPIR-V. `BSC_CFG_NOFLAT=1` disables it.
  - Used by 7 RE8, 110 RE9 and 30 Pragmata shaders. In-game, `BEER_BSC_LOG=1` tags them "state machine"; check their GPU cost.
- **`check_edges` also checks SPIR-V switch rules** (case constructs, fall-through). That caught 16 RE9 shaders the structurizer produced invalid switches for; they now use the fallback.

**Other features**
- 64-bit atomics: raw buffers through a uint64 view, groupshared `atomicrmw`/`cmpxchg` (Int64Atomics); signed image atomics.
- `SV_Barycentrics` (BaryCoordKHR / NoPersp).
- Mesh shaders (MeshEXT, SPIR-V 1.4). All 66 have the same output interface and execution modes as dxil-spirv.
- Mesh-linked pixel shaders (`bsc_translate_rs_linked`, same link map as Beer's dxil-spirv path). All 61 match dxil-spirv's linked interface. `translate_rs` now uses BSC for them too.
- Geometry shaders (streams other than 0 refused).
- Hull shaders: main calls the control-point function, then a barrier, then invocation 0 calls the patch-constant function, as dxil-spirv does.
- Domain shaders: TessLevel builtins with the Patch decoration, patch constants after the control-point rows.
- All 17 GS/HS/DS match dxil-spirv's interface and modes. The only difference: dxil-spirv also marks one integer DS output Flat, which has no effect.
- `builtin_var` is now keyed by storage class too, because the input and output Position of a GS or DS are different variables.
- Corpus tool:
  - `BSC_LIST=1` prints one line per failure;
  - `BSC_LINK_MS=<mesh shader>` translates a pixel shader as linked;
  - SPIR-V 1.4 modules are validated with the Vulkan 1.1 / SPIR-V 1.4 environment.

### In-game findings and current state (2026-12-08, later)

- **RE8 with every shader through BSC** (6000 in-game translations, 9 via the state machine): 300 s clean, visuals right. None of the state-machine shaders shows up among the expensive GPU entries.
- **State machine × big shaders = driver compile time.** RE9's 232-257 KB state-machine compute shaders took 30-46 s each in the driver (`[SLOWPSO]`, `BEER_BD12_PROF=1`), several in parallel. That ran RE9 into its 10.5 GB memory cap (MEMGUARD).
  - The fallback is now limited to functions of up to 100 DXIL blocks (`BSC_CFG_FLAT_MAX_BLOCKS`). Larger shaders go to dxil-spirv.
- **Pragmata crash** (`realloc(): invalid pointer` in `add_patch`): the rematerialization cache was a fixed 256-entry array right before `patch_at` in `Emit`. `remat()` recurses (annotateHandle → createHandleFromHeap), the bound was checked before the recursion, and the write after it overflowed into `patch_at`. The cache is now growable. An AddressSanitizer corpus tool (`bsc-corpus-asan`) runs all corpora clean, and LeakSanitizer reports no leaks.
- **Translations run on a 64 MB-stack thread** (`translate_big_stack`). Game threads' stacks can be small.
- **Tail duplication** (`tail_region` / `clone_region`, aliases, multi-definition SSA repair) is a retry after a plain structurizer failure. As a first strategy it made RE8 worse. It gains 12 shaders.

Coverage without the state machine (structured only):

| Corpus | Translated |
|---|---|
| re8sh2 | 6005 / 6010 |
| re9sh | 3068 / 3174 |
| pragsh | 1695 / 1719 |

With the size-gated state machine, the same numbers hold, because the failing shaders are the big ones (median ~1200 blocks). The remaining ~135 large shaders need a more general structurizer: "too many dispatch merges" (break-out dispatch chains when a hoisted merge sits in front of a block with other predecessors), and switch cases that branch out of the switch.

### Lessons
- Compare performance per shader with the GPU profiler. fps medians vary by ±3% between identical runs.
- Arithmetic must be deterministic across shaders, not only correct. Positions computed in several passes (prepass/main, shadow) must be bit-identical. Never leave fusing to the driver: emit Fma, or NoContraction mul+add.
- Check gameplay scenes, not only the menu.
- Validation does not prove meaning. Integer-width semantics were invisible to spirv-val.
- Every place that turns a narrow type into a wider one needs a wrap or sign rule.

### Next steps

1. Gameplay comparison: load a save via the control socket's key injection, then compare visuals and fps against dxil-spirv in demanding scenes. Use per-pass GPU timings (gpuprof) to find the passes where BSC is faster or slower.
2. Look for other places where BSC narrows or widens types, the same class as the 16-bit bug. Check half to float (min precision is fine, native 16-bit is not), 8-bit values, and wave ops on narrow types.
3. Differential testing of compute shaders against dxil-spirv: same inputs, compare outputs, with a timeout for infinite loops.
3. Missing features:
   - SV_ShadingRate (VRS)
   - GS/HS/DS
   - native 16-bit (shader flag bit 23 is refused today)
   - the CLASSES heap model (MUTABLE only today)
   - UAV counters with the split layout (to verify)
   - 64-bit atomics
4. Structurizer refusals:
   - "too many dispatch merges": a hoisted merge whose dispatch target re-enters the construct. Tail duplication is probably the right fix.
   - "branch leaves its construct" after a second hoist.
   - The rare "does not dominate" case: demote to Function variables instead of refusing.

### Structurizer: the last big shaders (2026-12-08, night)

Every corpus is now structured without the state machine (`BSC_CFG_NOFLAT=1`):

| Corpus | Before | Now |
|---|---|---|
| re9sh | 3068 / 3174 | 3174 / 3174 |
| pragsh | 1695 / 1719 | 1719 / 1719 |
| re8sh2 | 6005 / 6010 | 6010 / 6010 |
| re8sh | | 5238 / 5238 |

All modules validate. RE9's corpus translates in 33 s. The formerly refused shaders come out at 321 KB median, 511 KB max.

What was wrong, and the fixes:
- **"too many dispatch merges" was an endless loop.** A break-out dispatch for a construct became a selection itself and escaped the same way, so a new dispatch was made each round until the 256 cap.
  - **Multi-level breaks go through the enclosing merge.** When an escape target lies past the enclosing selection's merge (reachable from it), the edge is routed into that merge. The merge is made a dispatch first if it is not one (`is_dispatch`, `dispatch_add_edge`). The escape then becomes an ordinary exit to the enclosing merge.
  - **Merge clamp by reachability.** A construct's merge that lies past its enclosing merge (reachable, not only dominated) is clamped to the enclosing merge.
  - **Dominator walks stop at the loop boundary.** A loop body dominates the loop's merge, so walks from a block after a loop climbed into the loop and used a construct of a different loop. That was the cause of the clamp's regressions.
- **Cycle guard.** Any rewrite that makes a cycle fails right away (with `BSC_CFG_TRACE=1` the cycle is printed), instead of spinning until the 10 s watchdog. The hoist's "passes a merge" check uses reachability too.
- **Switch case rules.** A block of a switch that no case target dominates (code shared by several cases), or a case target entered from other cases, is reached through a dispatch block that becomes the switch's merge. Edges from inside the routed blocks stay direct, and so do merge predecessors reached from them; otherwise the dispatch makes a cycle.
- `BSC_CFG_TRACE=1` now also prints the failure reason of each attempt.

Tools: `/mnt/hdd2/beer-tools/bsc-corpus/build.sh` builds `bsc-corpus` there (durable; the scratchpad copy was lost).

## 2026-12-10 Phantom Blade Zero (UE5) corpus

Dump: `/mnt/hdd2/beer-trace/pbzsh` (14,629 DXIL shaders with root layouts). PBZ's own "Compiling Shaders" screen feeds its
whole PSO cache through Beer, so a 7 minute run with `BEER_DUMP_SHADERS` and no input fills the dump (the screen was at
4% after 2 minutes, so this is a part of the game's set). First 6000: 5730 translated, 0 invalid, 270 refused.

Refusals found and what was done (bsc_emit.c unless noted):

| Count (of 6000) | Reason | Fix |
|---|---|---|
| 167 | 64-bit image atomic (Nanite: `RWTexture2D<uint64_t>` + InterlockedMax) | DXIL declares the texture with a 32-bit component type; `compute_usage` now marks handles used by 64-bit atomics (through annotateHandle) and the resource becomes a uint64 image (R64ui, Int64ImageEXT, SPV_EXT_shader_image_int64), as dxil-spirv infers it. Loads return low/high halves in x/y (`split_u64`), stores join them (`join_u64`). |
| 46 | TIMEOUT (10 s watchdog) | bsc_cfg.c `shape_selections` re-ran `analyze` on every step (50,000 times on a 1,400-block shader). It is now skipped when the graph's shape hash is unchanged: 16.7 s -> 3.2 s on 61fbe1ddc3fd9396. That shader then ends as a normal refusal ("branch leaves its construct"). |
| 43 | cfg: restructuring made a cycle | fixed for the example (0bdb8563c4d94282): in `shape_selections`, an empty pad block that only forwards to the loop's merge or continue block (loop shaping puts one on each exit edge) now counts as a break/continue, so `if (x) break;` keeps its other arm as the merge. `BSC_CFG_NOPAD=1` turns it off. |
| 7 | DXIL ops 163/164 (Dot4AddI8Packed/U8Packed), 219/220 (Unpack4x8/Pack4x8) | added (32-bit operands) |
| 5 | atomic on a root buffer | 32-bit atomics on root (BDA) buffers allowed; 64-bit still refused |
| 1 | 2D compute derivatives (16x16 group) | open: dxil-spirv reshapes the group to 32x8 with linear quads and remaps the thread ids |

Corpus tool additions: `BSC_RAW_REASONS=1` (no digit masking in the reason table), `BSC_TIMEOUT=<s>` (watchdog).
RE8 corpus after these changes: 6010/6010 valid.

Later the same night:

- **Hoist budget.** `shape_selections` stopped after 64 hoisted dispatches ("branch leaves its construct"); UE5 shaders with
  long chains of one pattern need hundreds. Default now 4096 (`BSC_CFG_HOIST_MAX`). Of the 44 shaders this affected in the
  6000 sample, 19 then translate and validate.
- **Invalid output found and closed.** The other 25 ran out of the 100,000-step guard, and the loop then returned success
  with selections left without a merge: spirv-val "Selection must be structured". The loop now refuses with
  "selection shaping did not settle". This hole existed before tonight; it only needed a shader that reached the guard.
- **Speed.** `dominates` walked the idom chain and was called ~930 million times on a 2,800-block shader. `analyze` now
  numbers the dominator tree (`dom_number`: preorder + subtree size), so it is a range test: 37 s -> 7.9 s on
  07c32d0293387aa2. `BSC_CFG_SLOWDOM=1` restores the walk. Pragmata's 1719 modules are byte-identical either way.
- Still open: the 25 "did not settle" shaders (every hoist restarts all selections, so they need more than 100,000
  steps, and take ~8 s to refuse: too slow for in-game use), DXIL op 165 (WaveMatch, 1 shader), 2D compute derivatives
  (1 shader), "acceleration structure outside the descriptor heap" (115 plain `.dxil` files in the dump), and DXR
  libraries (not handled by BSC at all).
- Regression check after the pad fix: re8sh2 6010/6010, pragsh 1719/1719, re9sh 3174/3174, all valid.
- The dump grew to 57,202 shaders after a 25 minute unattended run on the compile screen.

**Full PBZ dump, 2026-12-10 01:40** (`/mnt/hdd2/beer-trace/pbzsh`, result list in `/mnt/hdd2/beer-trace/pbzsh-bsc-result2.txt`,
`BSC_LIST=1` gives one FAIL line per file): 57,157 translated and valid, 0 invalid, 166 refused. Of the 57,202 shaders
with a real root layout, 47 are refused: 44 "selection shaping did not settle", 1 2D compute derivatives, 1 DXIL op 165
(WaveMatch), 1 other DXIL op (cf42592c6952e2df, not looked at). The other 119 refusals are plain `.dxil` files without a
layout ("acceleration structure outside the descriptor heap"). The pass took 28 minutes, most of it in the 44.

### 2026-12-10 (night): the 44 large shaders, Coverage

- **Partial reset after a hoist.** A hoist used to drop every selection merge and redo them all, so the step count was
  selections x hoists; 44 PBZ shaders ran out of the 100,000 steps after ~8 s each. Every edge a hoist redirects starts
  at a block the hoisting header `hh` dominates, so now only selections `hh` dominates are redone
  (`BSC_CFG_FULL_RESET=1` restores the old behaviour). All 44 translate and validate, ~2 s each
  (07c32d0293387aa2: 1,585 graph analyses, 0.76 ms each, are 65% of that).
- **Coverage (op 91)**: `SV_Coverage` input, read as `gl_SampleMaskIn[0]` (cf42592c6952e2df).
- Regression: re8sh2 6010, pragsh 1719, re9sh 3174, all translated and valid.
- PBZ refusals left with a root layout: 2 of 57,202. `WaveMatch` + `WaveMultiPrefixSum` (44198f59dcb9cb39; dxil-spirv
  emits helper functions with loops for both) and 2D compute derivatives 16x16 (1aa31909f745d86f).

## 2026-12-17 DXR libraries (ray tracing pipelines)

BSC now translates DXIL libraries (`lib_6_x`: ray generation, miss, closest hit, any hit; intersection and callable are
mapped but untested) for `ID3D12StateObject` pipelines, under the same switch as everything else
(`BEER_SHADER_TRANSLATOR=beer` / `beer-strict`; `BEER_BSC_LIB=0` keeps libraries on dxil-spirv). A library that BSC
cannot translate completely falls back to dxil-spirv as a whole.

- **Binding model.** DXR pipelines do not use the root-signature (root-push) layout: `beer_d3d12_dxil_translate_library`
  numbers set-0 descriptors per pipeline, indexes the heap mirror (set 1, one array per class, binding 7 for raw /
  structured buffers as storage buffers) through push words, and reads the local root signature from the shader record.
  BSC does not reimplement that assignment: it asks for each resource through a callback (`BscLibContext.resolve`),
  which `bsc_lib_resolve` answers with the same `Collect` callbacks dxil-spirv's remappers use. Both translators
  therefore agree on a pipeline's layout, and libraries of one pipeline can go through different translators. BSC
  always uses storage buffers for raw / structured buffers (dxil-spirv's second attempt), so it needs the mirror's
  binding 7 (present whenever ray tracing is on, NVIDIA).
- **Local root signature.** Matched before the pipeline's resources, as dxil-spirv does: constants are read from the
  `SBTBlock` (ShaderRecordBufferKHR, members in declaration order, descriptors 8-byte aligned), root CBVs/SRVs are
  addresses in it, table registers are heap slots `(handle.lo >> 7) + range offset + register offset`.
- **Library resources** are global variables: a load of one (or of an element of a resource array) becomes the handle,
  `createHandleForLib` passes it on. SM 6.6 libraries declare some (cbuffers) as `dx.types.Handle` globals.
  `bsc_resource_load` marks those loads; the structurizer re-creates them where used, like handles.
- **Stages.** Entry arguments become the IncomingRayPayloadKHR / HitAttributeKHR (IncomingCallableDataKHR) variables;
  TraceRay copies the caller's payload into a RayPayloadKHR variable (one per payload type, Location = order) around
  OpTraceRayKHR. System values: InstanceID/Index, HitKind, RayFlags, DispatchRaysIndex/Dimensions, World/Object ray
  origin and direction, ObjectToWorld/WorldToObject (element [row][col] = column col, component row), RayTMin,
  RayTCurrent (RayTmaxKHR), PrimitiveIndex, GeometryIndex. IgnoreHit / AcceptHitAndEndSearch are terminators in
  SPIR-V: the rest of the DXIL block continues in a new unreachable block (as glslang emits them), and blocks ending
  with them take no part in post-dominance (`rt_dead_end`), else the structurizer shared the return block between two
  constructs (1 invalid any-hit shader).
- **Parser fix.** 575 of 583 libraries failed to parse ("bad gep"): a struct index of value 0 encoded as a null
  constant. `drill` accepts it.
- **Not done:** UAV counters (4 libraries), ReportHit / CallShader (none in the corpus), calls to non-inlined library
  functions (refused).

Offline (PBZ, `/mnt/hdd2/beer-trace/pbz-dxr-dump`, 583 libraries, local root signatures from the state-object dumps;
harness `/mnt/hdd2/beer-tools/dxr`, `build.sh` then `dxr <lib.dxil> <dump dir> [out dir]`):

- 577 translate, all valid (spirv-val, Vulkan 1.3, scalar layout); 6 fall back (4 UAV counter, 2 "too many dispatch
  merges").
- Descriptor layouts: identical to dxil-spirv's for every library (same registers, bindless words and heap classes).
- Per entry point (923), against dxil-spirv in storage-buffer mode (`BEER_DXIL_RT_SSBO=1`, diagnostic): identical
  counts of TraceRay, IgnoreIntersection, TerminateRay, samples, fetches, image reads/writes, gathers and atomics; BSC
  writes the incoming payload wherever dxil-spirv does.
- Size: 7.9% more function instructions than dxil-spirv's output, nearly all SSA form (BSC keeps phis, 3,793 in the
  largest module, where that dxil-spirv output has none) and edge copies. Not measured in game.
- Regression check: re8sh2 6010/6010, re9sh 3174/3174, pragsh 1719/1719, re8sh 5238/5238, all valid.
- In game: not run yet (PBZ is the target; `BEER_SHADER_TRANSLATOR=beer` with `BEER_BSC_LOG=1`).

### 2026-12-18 PBZ in game with BSC ray tracing

- `BEER_SHADER_TRANSLATOR=beer`, PBZ bamboo spot (SAMPLER_SETS, RS_HEAP_TLAS, MQ_LANES=0,0): RT image looks right
  (user), 553 RT entry points through BSC, none fell back, no device loss. Median frame 20.7 ms (~48 fps) vs 22.1 ms
  (~45) with dxil-spirv in the same session.
- But a burst of 4-5 frames at ~110 ms every 6-7 s with BSC, none with dxil-spirv. Found so far: the second BSC launch
  translated 3,603 of the first launch's 3,645 (shader, size) pairs again; the two launches wrote their cache files
  under different build keys (07cb6e49..., e0b8b628...). The key read its options (`BEER_SHADER_TRANSLATOR`, ...) with
  getenv at the first cache access, while the game's SetEnvironmentVariable goes to the host environment (likely cause, not proven). Now read
  once at load (constructor) and logged (`[SHADER-CACHE] build key`). Not yet confirmed in game (needs a cold and a
  warm launch).

### 2026-12-23 PBZ: BSC split (graphics / ray tracing), cache key confirmed

Bamboo spot, SAMPLER_SETS + RS_HEAP_TLAS + MQ_LANES=0,0, vkcount layer on in all three runs (same session, GPU link
gen4 x16, user standing still):

| Run | fps (vkcount) | fps (user) |
|---|---|---|
| dxil-spirv | 42-43.5 | 45 |
| BSC graphics, RT libraries on dxil-spirv (`BEER_BSC_LIB=0`) | 45.5-46 | 48 |
| BSC everything | 45-46 (two 1 s samples at 32) | 46 |

- Per frame, all runs: ~3,100 dispatches (600 direct + 2,500 indirect), ~3,100 compute pipeline binds, ~1,190 barrier
  calls, ~270 passes.
- The cache-key fix holds: key 9e151cbf761d70d2 on 12-18 (two launches) and on 12-23 (two launches); a warm launch
  translated 5 graphics shaders against ~10,400 cold, and the 6-7 s stutter bursts were gone.
- The 33 fps of the 12-18 warm launches did not come back. Those launches translated 8,415 RT entry points at boot
  (the game ran its full RT replay); today's and the first 12-18 launch translated ~550. Whether the full replay
  leaves the game in a slower state with BSC libraries is open; not reproduced.
- RT libraries are translated on every launch (not in the translation disk cache).
- Correction (12-23 sweep): the more likely cause of the 12-18 key change is `load_api()` called without `g_lock`
  inside `disk_cache_build_key` (a thread racing the first dlopen hashes "-" for vkd3d-shader). Not fixed by the
  option snapshot; still open. See docs/code-sweep-2026-12-23.md.
