# Code sweep, 2026-12-23 (offline, read-only)

Four reviewers read the D3D12 command path, the device/resource code, the shader translator and caches, and the Win32
platform layer. Nothing was run. "Verified" = the code was re-read by hand after the report; "reported" = reviewer
only. Nothing here is fixed yet.

## Likely bugs

| # | Where | What | Status |
|---|---|---|---|
| 1 | `graphics/d3d12/d3d12_shader_translator.c:761` | The disk-cache build key calls `load_api()` without `g_lock`. A second thread that arrives while the first is still in dlopen sees `attempted` set, gets 0, and hashes "-" in place of the vkd3d-shader file: a different key, so its files are unusable next launch. This is the likely real cause of the 12-18 unstable key (07cb... vs e0b8...); the constructor snapshot of the options did not address it. Fix: compute the key once under the lock / pthread_once. | verified |
| 2 | `graphics/d3d12v/bd12_raytracing.c:840-854`, `:691-693` | `get_accel()` returns a pointer into `buffer->accel[]`; a second `get_accel()` for a new entry in the same buffer can `realloc` the array, leaving the first pointer dangling (copy: `src` then `dst`; update build: `src` then new `dst`). | verified |
| 3 | `graphics/d3d12v/bd12_com.c:1245` | A batched queue Wait stores the raw `BD12Fence*` and drops the op's reference. A game releasing the fence before the next submit leaves a freed pointer and a destroyed semaphore in the next submit. | verified |
| 4 | `graphics/d3d12v/bd12_mirror.c:535` | The mirror refreshes its sampler binding only when `sampler_gen` changes, but CreateSampler on a real heap goes through a stack copy and CopyDescriptors never bumps it. Samplers written after the first mirror bind never reach RT / bindless pipelines. | verified (generation); visible effect unknown |
| 5 | `graphics/d3d12v/bd12_heapdb.c:905` | On a pipeline layout with different static samplers (set 2) only the CBV and sampler-table sets are re-set; sets 3 (SSBO metadata) and 4 (raw buffers) are also disturbed by Vulkan's compatibility rule and stay stale. NVIDIA tolerates it; check against the Adreno SSBO fault. | verified |
| 6 | `graphics/d3d12/d3d12_dxil_translator.c:485-500`, `:1343` | One RT pipeline can end up with libraries that disagree on storage buffer vs texel buffer for the same set-0 raw/structured register (BSC library + dxil-spirv fallback library, or a dxil-spirv retry that redoes only the current library). | verified in code; not seen in game |
| 7 | `graphics/d3d12v/bd12_cmd.c:121` | `NON_PIXEL_SHADER_RESOURCE` barriers lack the ray tracing stages (UAV and CBV branches have them). | verified |
| 8 | `platform/win32_missing_exports_table.inc:32-34` | `GlobalLock` / `GlobalUnlock` / `GlobalSize` (and `GlobalReAlloc`) are stubs returning 0 while `GlobalAlloc` is real (64-bit side). | verified |
| 9 | `platform/win32_missing_exports_table.inc:117,127,128` | `GetWindowTextW/A`, `GetWindowTextLengthW` stubs shadow the real implementations at `loader.c:36973`. | verified |
| 10 | `loader.c:16306-16348` | `WaitForMultipleObjects` has no mutex case: a mutex handle in the array returns WAIT_FAILED. | reported |
| 11 | `loader.c:22031`, `:24759` | Non-ASCII paths: FindFirstFile returns them, CreateFileW refuses them (error 1113), GetFileAttributesW mangles them. | reported |
| 12 | `platform/win32_environment.c:131` | Guest SetEnvironmentVariable writes the host environment with no name filter (PATH, HOME, BEER_*, VK_*); raw `environ` walks elsewhere are unlocked. | verified (forwarding) |
| 13 | `platform/win32_missing_exports.inc:500-501`, `:35` | `CLSIDFromProgID` / `GetErrorInfo` return S_OK without writing outputs; `HeapDestroy` is a no-op and every `HeapCreate` returns one shared heap. | reported |
| 14 | `graphics/d3d12v/bd12_rtpipe.c:720-742` | Shader-table handle map: removing one pipeline's handle tombstones an identical handle of a live pipeline. | reported |
| 15 | `graphics/d3d12/d3d12_shader_translator.c:701-725` | `disk_cache_dir()` returns NULL to a thread racing its first call (a few shaders re-translated per launch). | reported |
| 16 | `graphics/d3d12/d3d12_shader_translator.c:243-258` | Idle SPIR-V (10 s) is freed while a pipeline creation may still hold the pointer. | reported |

## Inefficiencies

| # | Where | What | Status |
|---|---|---|---|
| A | `platform/win32_native_heap.c:105`, `loader.c:4787/4819/4880/4898` | Every HeapAlloc / HeapFree / HeapReAlloc / HeapSize takes one global mutex (`beer_native_heap_contains`) before the striped locks. | verified |
| B | `platform/win32_virtual_memory.c:799-806`, `:888` | VirtualQuery scans page by page under the global allocation mutex; VirtualProtect calls it first; the mutex is held across mprotect/madvise. | reported |
| C | `graphics/d3d12v/bd12_bind.c:1100` | Compute pipeline bound before every dispatch (PBZ ~3,100/frame). `BEER_BD12_SKIP_REBIND_CS=1` exists; no gain measured on PBZ/RE8, untested at the RDR2 spot. | verified |
| D | `graphics/d3d12v/bd12_graphics.c:1503-1552` | A clear outside a pass is its own render pass; the next draw opens another with LOAD. Could fold into the next pass's load op. Matters most on tile-based phone GPUs. | reported |
| E | `graphics/d3d12v/bd12_extra.c:344-355` | A timestamp query ends the open render pass (only the reset needs to be outside). | reported |
| F | `graphics/d3d12v/bd12_rtpipe.c:762-803` | Every DispatchRays scans every shader-table record against every group handle. | reported, unmeasured |
| G | `graphics/d3d12/d3d12_dxil_translator.c:1198`, `bsc/bsc_emit.c:4725` | RT libraries: re-parsed once per entry point, one 64 MB-stack thread per entry, no memo and no disk cache (8,415 entry translations at PBZ boot for 923 distinct). A cache key must include the shared descriptor numbering at entry. | reported |
| H | `graphics/d3d12/d3d12_shader_translator.c:777-787` | Disk cache file names lack the build key: switching translator/options overwrites the other variant's files. | reported |
| I | `graphics/d3d12v/bd12_com.c:345-361` | `com_defer` takes `submit_lock` for every released object, queuing streaming threads behind submits. | reported |
| J | `graphics/d3d12v/bd12_rtpipe.c:223` | Releasing an RT state object takes the RT cache write lock and waits for running pipeline compiles (on the submit thread). | reported |
| K | `loader.c:21170-21275` | Case-insensitive directory cache: 96 entries, global mutex held across opendir/readdir. | reported |
| L | `loader.c:16466`, `:19859` | Default WaitForMultipleObjects polls at 1 ms; alertable waits slice at 10 ms. | reported |
| M | `graphics/d3d12v/bd12_cmd.c:484-487` | A barrier on another subresource of an image already in the batch flushes the batch. | reported |
| N | `graphics/d3d12v/bd12_graphics.c:644-668`, `:1097-1114` | Viewport/scissor re-emitted without comparing; vertex buffers re-resolved under a rwlock on every pipeline change. | reported |

## Dropped (false alarm)

"Uncached getenv in hot paths" (two reviewers): every source is compiled with `-include platform/beer_env.h`, which
replaces `getenv("LITERAL")` with a per-call-site cached value. After the first use it is one atomic load.

## 2026-12-24: first four fixes applied (built, not yet run in a game)

Backups of the files before these edits: `/mnt/hdd2/beer-tools/sweep-fixes-bak/`.

1. **Cache key race** (`d3d12_shader_translator.c`): new `disk_cache_prepare()` sets up the cache directory and build
   key under `g_lock`. It was already done on the plain path (`beer_d3d12_translate_shader`) but not on the
   root-signature path (`translate_rs`), which is the one nearly every PBZ shader takes. Both call it now.
2. **Dangling acceleration-structure pointer** (`bd12_raytracing.c`): the build and copy paths look the source up
   again after a lookup that may have created the destination. Not fixed: two threads recording builds into the same
   buffer can still reallocate the array under each other (pointers are used outside `view_lock`); that needs stable
   storage for the entries.
3. **Fence in a batched Wait** (`bd12_com.c`): the batch holds a reference (`batch_wait_refs`) until it is sent.
4. **Stubs** (`win32_missing_exports_table.inc`, `loader.c`): `GetWindowTextW` / `GetWindowTextLengthW` point at the
   real implementations; `GlobalLock` returns the handle, `GlobalSize` is the heap size, new `impl_GlobalReAlloc` and
   `impl_GlobalUnlock`.

Checks: loader builds with no new warnings; `make test-native-loader` passes. `make test-d3d12v` and
`make test-bd12-rt` do not link (their source lists are missing newer files such as the checkpoint and GPU profiler
code); that was already so before these edits.

## 2026-12-24 (afternoon): tests repaired, two more fixes

- **Test targets repaired.** `make test-d3d12v` and `make test-bd12-rt` now link the loader's object files plus
  `graphics/d3d12v/bd12_test_stubs.c`, so new bd12 sources need no list in the Makefile. Stale test code updated:
  the RT test issues the application's barriers and flushes queued builds itself (the COM layer does that for games);
  the com test no longer expects "pending" for a serial it pokes, accepts barycentrics in OPTIONS3, and gets
  `BEER_BD12_FLIGHT_RECORDER` from the Makefile (BEER_* lookups are cached at first use). All pass, with the fixes in.
- **Bug 6, mixed buffer modes in one RT pipeline** (`d3d12_dxil_translator.c`, `assign`): a register read as a raw or
  structured buffer now gets one set-0 binding per mode (storage buffer / texel buffer) instead of one binding that
  two libraries declare with different descriptor types. Nothing changes when all libraries agree. Offline check: the
  dxr harness gives identical results before and after on all 583 PBZ libraries (577 OK, the same 6 fallbacks). The
  mixed case itself (two libraries in one pipeline) is not covered by the harness and is untested.
- **Bug 7, barrier stage** (`bd12_cmd.c`): NON_PIXEL_SHADER_RESOURCE includes the ray-tracing shader stage.

Not yet run in a game: any of the six fixes. The shader translator sources changed, so the translation cache key
changes once: the next launch of each game translates its shaders again.

**Minecraft, 2026-12-24 13:41 and 13:44:** both runs lost the GPU device (kernel: Xid 31, read at address 0) right
after `[BD12] VRAM full: heap ... placed in system memory`. LM Studio's llama-server held 14.6 of 16 GB of VRAM. The
two runs on 12-23 (23:01, 23:10) have no VRAM-full line and no failure. Not yet separated: whether the Xid is only the
full VRAM or also a bug on the out-of-VRAM path (Beer should not fault at address 0 when an allocation fails).

## 2026-12-24 (later): platform fixes with unit tests, sampler refresh behind a switch

All in `loader.c` / `platform/` unless noted; backups `loader.c.pre-wfmo`, `loader.c.pre-utf8` in
`/mnt/hdd2/beer-tools/sweep-fixes-bak/`. New cases in `tests/native_sync_contract_test.c` (`make test-native-sync`).

- **#10 WaitForMultipleObjects with a mutex** (confirmed, fixed): `wait_handle_poll` has a mutex case (signaled while
  unowned or owned by the caller; taken when consumed). Test: "mutex in a multiple wait".
- **#13 COM stubs** (confirmed, fixed): `CLSIDFromProgID` returns CO_E_CLASSSTRING with a null CLSID; `GetErrorInfo`
  returns S_FALSE with a null pointer. `HeapDestroy` left alone: `HeapCreate` returns one shared heap by design, so a
  no-op is right for it.
- **#11 non-ASCII paths** (confirmed, partly fixed): new `beer_wide_path_utf8()`; `CreateFileW`,
  `GetFileAttributesW`, `PathFileExistsW`, `CopyFileW`, `GetDiskFreeSpaceExW`, `AddDllDirectory` and everything using
  `windows_wide_path_to_ascii` (`DeleteFileW`, `RemoveDirectoryW`, ...) now pass UTF-8 on. Test: "non-ASCII file
  names" (create, stat, list, delete a name with accented, CJK and emoji characters). Not converted: the
  `wide_ascii_copy` users (private-profile/ini functions) and any other W function with its own narrowing loop;
  the ...A functions still take their bytes as UTF-8, not the ANSI code page.
- **#8/#9 tests added** for the Global* functions and the GetWindowText table entries.
- **#4 mirror sampler refresh** (`bd12_heapdb.c`): implemented behind `BEER_BD12_MIRROR_SAMPLER_GEN=1`, off by
  default (it changes binding behaviour: every sampler write makes the next mirror bind rewrite the sampler array).
  To test on PBZ with ray tracing.
- **#15** (`disk_cache_dir` race) is covered by `disk_cache_prepare()` from the first batch.

Checks on the final build: `make test-d3d12v`, `test-bd12-rt`, `test-native-loader`, `test-native-sync` all pass.
Still nothing run in a game.

Still open from the list: #5 (stale sets 3/4), #12 (guest environment forwarding), #14, #16, the cross-thread part
of #2, and every inefficiency (A to N).
