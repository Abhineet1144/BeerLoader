# Beer Loader — Active Development Context

## FH6 timed shutdown with saved Manager settings (2026-12-28)

Replayed the saved Manager loader arguments and environment from the earlier
mip-count run (default prefix, configured Steam backend, Xbox services and
sign-in, shader cache and 30 FPS). Used a bounded user service and passive
tracing in place of the original Manager scope. No guest code, wait results,
or launch identity fields were changed. EXE hashes matched on all three runs.

| Run | Last verified stage | Worker wait start / timeout | Teardown and outcome |
| --- | --- | --- | --- |
| `fh6-manager-shutdown.2goujnvl` | Start Game; no automated input | 4.576 / 163.654 s | Guest self-termination, code 0, at 164.727 s |
| `fh6-manager-stage.iy3x5f12` | Driving controls, first sampled at 117.950 s | 4.668 / 198.327 s | Helper at 198.578 s, then SIGSEGV; runner ended at 201.817 s |
| `fh6-manager-stage.n0w4gqon` | Driving controls, first sampled at 114.799 s | 4.571 / 151.081 s | Helper at 151.333 s; guest self-termination, code 0, at 152.183 s |

- Both controls-screen runs exercised successful fiber creation and switching
  on thread 13. Neither verified controllable driving. The repeat's fault
  metadata probe did not reproduce the SIGSEGV; its clean guest exit shows
  that the crash is not necessary for the timed shutdown.
- In all three runs, the worker armed its private, initially nonsignaled
  manual-reset event before Start Game. No signal on that event was logged.
  The requested intervals (159.078, 193.659 and 146.510 s) returned
  `STATUS_TIMEOUT` just 59–60 microseconds after the requested duration,
  then the worker's separate 250 ms wait timed out. In the two controls
  runs, helper creation was logged at that short wait's return to within
  1 ms. In the first controls run, the two sibling workers also timed out
  and traversed the same continuation/fault sequence without exiting the
  process at those points. This is not an early Beer wait expiry, or a
  deadline first armed when the controls screen appears.
- The missing discriminator is the corresponding worker's wait status and
  follow-up on native Windows during a successful run; the existing Windows
  captures don't contain it. A successful wait would direct the investigation
  to the event producer. A timeout without teardown would direct it to the
  post-wait path. Repeating the same Linux timer measurement cannot decide
  between those cases. No runtime fix was made in this pass.

## FH6 fiber-local storage isolation (2026-12-28)

- Separated the process-wide FLS index namespace from TLS. Ordinary threads
  and converted root fibers share the same per-thread FLS values; child
  fibers have their own values. A generation change invalidates stale values
  after free/reuse on other threads and suspended fibers. Switching fibers
  no longer reads or writes TLS. FLS destruction callbacks remain unsupported.
- The namespace contract failed on the old implementation. The new tests
  cover overlapping TLS/FLS indexes, conversion both ways, child isolation,
  and reuse while another thread or fiber still holds the old value.
  Loader build and full `test-input` passed. The standalone SEH build also
  needed `_GNU_SOURCE` for the existing `process_vm_readv` diagnostic.
- `fh6-fls-render-stage.wajfq5yb` captured 62 frames through Beer's renderer.
  Manual review confirms the Start Game screen and, later, the game's
  **Invalid Gaming Services Detected** dialog. No automated menu input was
  sent and no fiber calls were logged, so this is not a stage-matched test of
  the new FLS code. The direct run did not supply a Steam launch context or
  the Manager's Xbox services/sign-in settings. Worker 50 still returned
  `STATUS_TIMEOUT` after 191.481 s and the guest requested self-termination
  with code 0 (197.416 s total). Two earlier direct runs also timed out, but
  their screenshot capture failed. The EXE hash matched before and after
  all three runs. Neither a causal shutdown fix nor driving is established.

## FH6 pre-wait System32 backing-file comparison (2026-12-28)

- Paired thread 8's native file-open results with their paths up to the
  first worker-50 wait at 4.309 s in `fh6-mapped-name.AxEobacE`.
  Six distinct System32 paths accounted for 24 successful opens; the
  other 40 accounted for 200 `STATUS_OBJECT_NAME_NOT_FOUND` returns.
  No individual path had both outcomes. All 40 failed paths have a
  same-named backing file in the mounted Windows System32 directory.
- This verifies an upstream difference in files available to open, not
  that the guest opened those files on Windows or acted on the missing
  files in Beer. Any comparison must keep module identity/backing coherent;
  pretending a Beer-built image was loaded from an unrelated native file
  would test a different configuration. No file or runtime changes made.

## FH6 shutdown-worker startup caller (2026-12-28)

- Read-only disassembly mapped the live thread-creation return site
  `img+0x546ca16` to a generic routine at `img+0x546c9d0`. The call at
  `img+0x546ca11` takes the pointer already stored at offset `0x158` in its
  source object; the small native-creation wrapper forwards that pointer.
  It does not compute the role from the wait status or assign a new role.
- Two startup event-creation stack scans on thread 8 (4.735 and 4.739 s,
  `fh6-event-handoff-dec27.19floie8`) independently show `img+0x546c843`
  alongside the worker callback candidates. This is the return after the
  direct call to the generic routine from `img+0x546c830`, a function that
  forwards an existing source object. The scans are not stack unwinds.
  No direct relative call or jump to `img+0x546c830` was found in the
  on-disk text scan; an indirect call or runtime-generated path remains
  possible. The other static caller was not corroborated in these stacks.
- The missing evidence is who initializes the source object, not how long
  Beer waits or how `NtCreateThreadEx` passes its argument. No game run,
  game modification, or Beer runtime change in this pass.
- Compared all nine matching six-word argument snapshots in three archived
  runs. After normalizing the self-pointer, the only difference was the
  role (`1`, `3`, `6`); the callback, other captured words, native flags
  (`0x44`), zero-bits, stack sizes and null attributes matched. This rules
  out a distinct creation option for role `3` in these captures, not a
  difference in unobserved state. The neighboring stack candidate at
  `img+0x546c762` is a return after initialization of another object; it is
  not evidence of a write to the role field. Further passive scans at the
  creation syscall cannot observe the earlier store.

## FH6 Steam PID association vs. running state (2026-12-28)

- The user confirmed the Windows shortcut supports driving for more than
  four minutes. No additional Windows boot is planned for this comparison.
- The two Dec 28 shortcut captures independently reproduce
  `CreatingProcess` → official `Game process added` → `WaitingGameWindow`
  in the Steam console. Game Recording logs an official start (recording
  disabled) and stop about 4.7–4.8 s apart; the process tracker hands off
  the same PID to 480. Console times have one-second precision.
- The recording service also logs `Adding process … for gameID 2483190`
  for the Dec 21 Explorer PID 432 and all three Dec 28 Explorer PIDs
  (13088, 15020, 21676). In those same launch windows its start marker is
  for 480, and the console/process tracker adds those PIDs only for 480.
  A recording-service PID association is therefore not the official
  running-state transition. The best supported tile clue is the client
  registering official FH6 as running during shortcut launch, not merely
  matching the EXE/PID to that ID. The private decision that registers
  the official running state and the exact UI update are still unknown.
- This does not explain Beer's shutdown. Existing worker traces place the
  exit-path divergence after the shared short wait and before the next
  performance-counter result, with distinct worker inputs already present
  at creation. That is a better Linux-side investigation point than adding
  further Steam ID traces or changing wait durations.

## FH6 genuine Steam launch environment option (2026-12-28)

- Windows Steam's saved shortcut uses the EXE directory and no extra
  launch options. The shortcut route had Steam as parent; the direct route
  had Explorer. The action matched the saved non-Steam shortcut, but while
  in `CreatingProcess` Steam tracked its PID under official FH6 AppID
  2483190. At +6 s it removed that PID from the official running list and
  tracked the same PID under 480. The direct PID was tracked under 480 from
  the start. The genuine Linux/Proton shortcut also logged an official-ID
  process add during `CreatingProcess`, but its tracked launch PID exited
  about nine seconds later. The logs do not identify the client rule that
  selected the official ID or establish why the Windows process lasted longer.
- Added `BEER_STEAM_INHERIT_LAUNCH_ENV=1` and its Manager switch. They
  preserve inherited Steam variables without providing absent app/game IDs.
  Default launch policy, backend selection, Steam ownership checks, guest
  parent reporting and teardown behavior remain unchanged. Loader build,
  O0/O2 launch trace contracts and six Manager launch tests passed.
- Direct control with no inherited Steam fields confirmed zero presence in
  the initial PEB, yet thread 50 still returned `STATUS_TIMEOUT` at
  199.263 s and requested exit at 200.258 s. EXE SHA-256 unchanged. Private
  trace: `fh6-inherit-direct-dec28.x_cf4j82`. This was not a Steam launch.
  See [genuine Steam shortcut comparison](docs/steam-inherited-launch.md)
  for the remaining live A/B and Windows environment capture.

## FH6 "vector too long" fixed: GetDesc mip count (2026-12-28 evening)

- **Cause:** a texture created with MipLevels 0 (full chain) kept that 0 in the description `ID3D12Resource::GetDesc`
  returns. Windows reports the real count. FH6 creates a 256x256 cubemap that way (CreateCommittedResource3) and sizes its
  per-mip view list from the answer. `resource_parse` now stores the resolved count. The COM test covers a cubemap, a
  2D and a 3D texture and an explicit count; it fails with the write-back removed and passes with it (whole test: PASS).
- **In game:** `fh6-mips-1228` and `fh6-mips2-1228` had no such throw. World data (GeoChunk, InitialDrive, sky, cars) streams,
  6600+ graphics pipelines, VRAM 2.3 -> 6.6 GB, 30 fps (the entry's cap) on the driving-controls screen. No driving seen.
  First run compiled pipelines at ~1 fps and ended silently at 133 s (exit code not recorded). The second entered the
  known teardown (caller img+0x546c5f0) and ended with SIGSEGV at ~170 s.
- **Still open, not pursued:** the timed shutdown. It also fired at ~5 s, before a swapchain, in some launches (manager
  and script, 07:09 build too); a plain relaunch got through. Not caused by this work.
- **FLS is now per fiber** (was plain TLS): a switch exchanges the slots FlsAlloc handed out. Threads without fibers behave
  as before; destruction callbacks are still not invoked. Fiber contract passes. It did not fix the throw. The full
  native-loader suite was not run after these loader.c changes.
- **Diagnostics added:** `BEER_API_RING=1` with `BEER_API_TRACE=1` keeps each thread's last 384 calls (Win32 and ID3D12Device
  methods) in memory, printed on a C++ throw with `BEER_CXX_THROW_TRACE=1`. `BEER_CXX_FRAME_REGS=1` prints each frame's
  registers and the data they point at. `BEER_API_TRACE_THREAD` now logs return values.
- Noted, not a known problem: D3D12SerializeRootSignature returns Beer's private BEERRSIG blob, not a DXBC container.
- Backup from before this work: /mnt/hdd2/beer-tools/fh6-fls-bak-1228.

## FH6 loading: Win64 fibers (2026-12-28)

- Implemented same-thread Win64 fiber creation, conversion, switching and
  deletion. Switches commit after the outer API call finishes, with real
  guest stacks, TEB bounds and nonvolatile register restoration. Native
  tests exercise actual import thunks and worker return/cleanup. This is a
  subset: no cross-thread migration, callback-nested switches, stack guard
  growth or new fiber-local storage semantics.
- `fh6-fiber-load.we3k7_29` confirmed thread 13 repeatedly switched fibers
  and streamed `media/ShadersDXIL.zip`, beyond the UI/audio reads observed
  on the prior spinner run. It hit an unhandled C++ exception at 114.733 s,
  before the worker-50 deadline. Two follow-ups reproduced the failure:
  `std::length_error` ("vector too long") from a guest resize of 16-byte
  elements. In `fh6-fiber-unwind.4r02mtrc`, SEH unwound 22 guest frames
  within the fiber stack and found no language handler before the entry
  bridge. The oversized count's producer has not been established. Shader
  reads happened nearby, but are not proven causal. No driving and no
  change to shutdown timers or game files.

## FH6 exit-decision checkpoints (2026-12-28)

- Stage-matched run `fh6-driving-stage.7vlzqucq`: Enter on the verified
  Continue menu at 113.121 s, then thread 13 hit the unsupported
  `ConvertThreadToFiber` and `CreateFiber` calls at 114.253 s. The
  driving-controls spinner matched from 116.549 through 129.669 s, with
  no interactive driving observed. Once the spinner was visible, traced
  `ReadFile` calls touched only a radio audio bank and the UI texture archive
  `media/UI/Textures/Data_Bound/Anthem.zip`. All six queued archive reads
  completed at full length in 0–35 ms at log resolution, last at 130.125 s.
  That does not demonstrate guest consumption or a world-load read. Thread
  50's startup wait timed out at 129.830 s, 56 μs beyond its requested
  duration; the process ended with SIGSEGV at 132.188 s, with no logged
  self-termination in this run. The repeated fiber failures are a concrete
  loading-path compatibility gap, not evidence that they arm the exit timer.
- Capture controls: `fh6-driving-stage.jevqfv9f` only sampled one early
  unclassified frame, never sent input, and self-terminated at 140.071 s.
  Switching to a visible window owned by the test unit's PID fixed capture
  in `fh6-driving-stage.jpujgr4s`: Start Game and the local-save prompt
  cleared, but the separate Continue menu remained until a clean guest
  self-termination at 178.357 s, with no fiber calls logged. The same menu
  was recognized and selected in the stage-matched run above. All three
  EXE hashes matched their respective pre-launch hashes.
- Loading follow-up: in `fh6-load-io-dec27.phb3g0wq`, all 10,367 queued
  reads paired with successful worker completion records; the 99th percentile
  was 1 ms and the largest logged interval 39 ms. The 18 reads after 140 s
  all returned their requested byte count, but batches were submitted about
  eight seconds apart. This doesn't demonstrate that the guest consumed
  those completions or that the late batches were world assets. The video
  continued advancing until immediately before exit.
- Fixed `BEER_READ_TRACE` attribution: it now snapshots the path for each
  read instead of reporting it only on first sight of a recycled numeric
  handle. The native-loader contract reads two different paths using the
  same handle number and verifies both labels. In `fh6-loading-path.guw7_035`
  26 handle numbers were observed with multiple paths. This passive run
  was not stage-matched to the driving-controls spinner: after 95 s it read
  only the start-screen movie and two audio banks, with no logged fiber call.
  The guest exited at 135.359 s; EXE hash matched. No loading or shutdown
  fix is established. Use the corrected trace after Start Game to separate
  movie reads from world asset requests rather than tuning worker count.
- Fixed two AMD64 exception-frame layout discrepancies at the hook boundary:
  Beer left the legacy `CONTEXT_EX` descriptor zeroed and placed the machine
  frame at `0x588` instead of `0x590`. The reference is Wine's x64 exception
  stack layout and legacy context descriptor. Extended XSAVE state is not
  advertised or added by this change. A synthetic SIGILL against the actual
  forwarding path failed on the old descriptor and passes with the corrected
  descriptor, frame offsets, exception record, and stack canaries. Dispatcher
  and native-loader suites passed. In `fh6-ki-frame.0ssg3epr`, all three
  workers still returned through the same hooked-dispatch route, all six
  scalar comparisons matched, and the 125.589 s private wait timed out as
  requested. Helper at 130.184 s, clean guest self-exit at 130.900 s. EXE
  hash matched. The layout defect is fixed; it was not sufficient to explain
  this shutdown, and interactive driving remains unverified.
- `fh6-dispatch-origin.w2tsw3l9`: after the common illegal-instruction
  fault, Beer forwarded all three workers through the guest's hooked
  `KiUserExceptionDispatcher`. Each second `NtContinue` came from the same
  guest syscall site and used the exact context address Beer had forwarded,
  now with a different RIP for each worker. Beer's built-in dispatcher did
  not see that same frame in the observed interval. This places the rewrite
  between delivery to the guest hook and the second syscall; it does not
  identify the instruction that writes the RIP or the reason for choosing
  it. The seven measured restore fields still matched on all six calls.
  Helper at 185.780 s, guest self-exit at 186.459 s; EXE hash matched and
  native-loader tests passed. Next Beer-owned check: validate the exception
  record and frame supplied to the hook with an independent synthetic
  contract. No guest code, timers, or trust results were changed.
- `fh6-continue-compare._2xggy5x`: opt-in `BEER_EXIT_CONTINUE_COMPARE`
  compared seven selected scalar fields (RIP, RSP, EFLAGS, RAX, RCX, RDX,
  RBP) in the guest's input against the prepared Linux resume frame. All
  six checkpoints across the three workers matched (`flags=0x10001f`).
  Their respective RCX values 6/1/3 were already in the first requested
  contexts at the common RIP and persisted across the common SIGILL. The
  guest supplied distinct destination RIPs on the second request, before
  Beer restored them. The next native services again differed (process
  query, close, QPC). This rules out a discrepancy in the seven measured
  fields at the restore boundary, not unmeasured register groups, the
  instructions that produce those contexts, or the shutdown predicate.
  Thread 50's 203.066 s wait timed out as requested; helper at 207.659 s,
  guest self-exit at 208.259 s. EXE hash matched; native-loader suite passed.
  No gameplay or causal fix. Investigate what prepares the second contexts
  rather than repeating this comparison at the same boundary.
- In 19 archived traces with paired native QPC readings bracketing thread
  50's short wait/continuations, the guest measured 250.3084–250.5138 ms.
  After the expected timeout, every trace logged the same successful
  service sequence: QPC, signal notification event, create event, create
  helper. No failed service result is visible in that window. In four
  captures with the common fault and a second `NtContinue` marker on all
  three workers, the first subsequent logged services already differed:
  process query on 47, close on 48, QPC on 50. Thread 50 reached that QPC
  within one millisecond at log resolution, so the first visible divergence
  is before the counter is returned, not a result of that counter value.
  A synthetic native-loader contract now checks redirecting RIP and RCX,
  restoring the other selected registers, preserving the Linux FP frame
  tail, and leaving integer/FP state untouched on control-only continuation.
  The suite passed; this does not test execution inside the guest reservation
  or prove the live context correct. No new game run or runtime change.
- `fh6-natural-order.ckq927bk` added 32 startup samples. In each, both
  selected wait handles matched their respective event-creation stack
  candidates at `img+0x5369f9c`; exact thread-creation argument logging was
  not enabled. All 32 were deliberately stopped after normal order was
  detected, and the EXE hash matched. A broader search of 414 FH6 logs
  found 77 paired startup traces overall and still only the one archived
  reversal, with neither of those two waits observed returning. Do not
  treat this as a completed test of the ordering hypothesis.
- In 19 complete signal/helper/query sequences, thread 50's notification
  event signal and helper creation share the same millisecond timestamp;
  its debug-object query follows 150–151 ms later. That particular query
  cannot explain helper creation. No runtime behavior changed.
- Compared first-wait deadlines to distinguish the worker's role from
  being last to wake. In the 21 archived startups with all three first
  waits, the only reversal was `fh6-startup-order.1CQZ6EiT`: thread 50
  was due 6.741 s before thread 48, but the capture stopped at 18.469 s,
  before either deadline. In 16 completed captures with both long-wait
  returns and a visible helper creation, the helper started 27.287–113.070 s
  after thread 48's long wait returned. The condition remains unresolved.
  Two bounded batches (`fh6-natural-order.4qr7rrcx` and
  `fh6-natural-order.6ms2dgb8`) added 24 startups. All had normal order
  and were deliberately stopped, not guest exits; both batches verified
  the EXE hash. No deadlines, synchronization, or guest code were changed.
- A case-insensitive inventory found none of the 40 repeatedly missing DLL
  names in the active prefix's `Windows/System32` or either configured runtime
  directory. The synthetic native-loader test now reopens the returned mapped
  filename through `GLOBALROOT`: the absent file returns name-not-found;
  placing a real fixture at the same path makes the native open succeed and
  return the expected bytes. The native-loader suite passed. In the 18 s
  `fh6-resolver-check.CPYQHPOu` launch the optimized resolver logged no
  disagreements with its full component walk. All 40 names still failed
  (192 attempts rather than 200; four paths had two fewer attempts each).
  Thread 50 armed at 4.450 s and a swapchain appeared at 7.156 s. The
  launch was stopped at the diagnostic cap, not by the timed shutdown, and
  the EXE hash matched. This points to absent backing files, not a demonstrated
  `GLOBALROOT` translation bug. The effect on the shutdown decision is unknown.
- Batch comparison of `fh6-event-use.rfY6Svkp` and
  `fh6-mapped-name.AxEobacE`: the creator thread's **2,719 logged
  syscall-name/status pairs are identical in order** before thread 50's
  first wait. This comparison does not include output buffer contents and
  both captures eventually exited, so neither is a working control.
  In each trace all 200 pre-arm `NtCreateFile` name-not-found results refer
  to 40 distinct `GLOBALROOT` System32 DLL paths, five attempts per path;
  none of those exact paths subsequently opened successfully before arming.
  Examples are `wintrust.dll`, `d3d12.dll`, `crypt32.dll`, and `winhttp.dll`.
  Beer can publish a System32 module name through its loader list even if
  the module is an in-memory compatibility implementation with no backing
  file. The missing paths are a concrete startup difference, not evidence
  that the guest uses those failures to decide to exit. Do not create fake
  system binaries or alter trust results. No production changes or live
  rerun were made for this comparison.
- Audited the pre-arm native APIs using the existing installation only.
  Thread 8 made 168 successful `NtQueryVirtualMemory` class-2 mapped-name
  queries before arming. An independent synthetic-image fixture reproduced
  a host SIGSEGV in the old name wrapper on a buffer crossing into a
  `PROT_NONE` page. The wrapper now checks both output spans and returns
  `STATUS_ACCESS_VIOLATION` for inaccessible output; valid output and
  undersized-buffer behavior are covered by the passing native loader suite.
  In `fh6-mapped-name.AxEobacE` all 168 pre-arm queries still succeeded;
  thread 50 armed at 4.309 s, started the helper at 193.108 s, and requested
  self-exit at 193.699 s. This fixes a Beer API defect, not the observed
  timed shutdown. The game EXE hash matched; driving remains unverified.
- In 14 archived captures with the first thread-50 event and the shutdown
  helper, the worker armed at 4.338–4.927 s, before the first BD12 game
  swapchain (6.825–8.150 s). In the ten captures with a logged Forza HTTP
  401, the first such response was at 97.562–145.324 s. In the full
  event-use run, the first logged Steam ticket denial was at 41.282 s,
  also after arming. The early `ownership: appid=` message only reports
  app-ID selection; the provider later explicitly denied the ticket.
  In `fh6-startup-order.1CQZ6EiT`, `game_session` and `games_played`
  received transport replies and `SteamInternal_SteamAPI_Init` returned
  OK at 3.135 s. The worker armed at 4.395 s. There was no logged base-app
  `BIsSubscribedApp` call or Steam ticket RPC before arming; the first
  logged subscription queries were for other IDs at 9.309 s. The run was
  deliberately stopped at the startup cap and the EXE hash matched.
  This excludes the observed late failures as the initial arm trigger,
  not a possible early startup/authorization cause or later contribution.
  A comparison via the official Linux Steam Library entry on an account
  with verified access is still missing; shortcut tracking and API-init
  success are not entitlement evidence.
- `fh6-event-use.rfY6Svkp` enabled `BEER_EVENT_TRACE_USE=1` with creator
  selection, adding scalar records for native creation naming, single/multiple
  waits, local duplication and promotion to cross-process shared memory. Only
  six of 128 available records were used: each of workers 47/48/50 created
  one unnamed, initially unset manual-reset event and waited on its own
  event. There was no other waiter, duplication, cross-process sharing, or
  signal/reset/pulse/close logged for those events before shutdown. Thread 50's
  event was `0x60000068`, not the `0x600003ac` seen for thread 50 in earlier
  runs. It successfully signaled thread 8's distinct startup acknowledgment
  `0x6000006c` at 4.344 s; thread 8's wait returned success. Thread 50's own
  wait expired at 197.951 s after its requested 193.607 s, then the usual
  250 ms wait expired, helper creation followed at 198.202 s, and self-exit
  followed at 198.794 s. This is consistent with a private delay rather than
  a missed acknowledgment. API tracing cannot rule out in-process publication
  of the raw handle or establish why the guest armed the shutdown worker.
  Build/native-sync passed; the EXE hash matched, and no event state or
  timeout semantics were changed.
- Across 13 archived captures containing the complete thread-50 sequence,
  the guest requested a non-alertable relative wait of 156.076–206.306 s
  on an initially unset manual-reset event. All returned `STATUS_TIMEOUT`,
  55–62 µs after the requested duration. No set, pulse, reset or close
  was logged on that event before the wait returned. The shared 250 ms
  wait timed out 250–251 ms later; the helper-creation syscall followed
  within one millisecond at the log's resolution. In the ten captures
  with a logged self-termination, it followed helper creation by
  0.791–0.990 s. The timing follows the guest's varying deadline, not an
  early Beer wake-up. The native-sync fixture separately verifies an unset
  timeout and a successful wake by `NtSetEvent` after a waiter has blocked.
  This does not establish that a guest signal was expected or explain what
  selects the helper path; prioritize those questions over late teardown.
- `fh6-resume-owner.yBlhh1lN` matched the second destinations for threads
  8/47/48/50 to the same Beer-tracked guest allocation at `0x14c300000`,
  size `0x1008000`. None matched Beer's loaded-image registry; the probe
  also positively identified the main image at other resumes. In the short
  repeat `fh6-resume-origin.MD5dmzbh`, a guest `NtAllocateVirtualMemory`
  at `img+0x548997e` created that exact reservation at 1.845 s with
  `MEM_RESERVE | MEM_COMMIT` and `PAGE_EXECUTE_READWRITE` (requested base
  `0x14c307000`). Threads 8 and 47 subsequently resumed into it in the same
  run. The repeat was deliberately time-limited to startup, not a game exit.
  The full ownership run started the usual helper at 180.103 s, then ended
  with host SIGSEGV rather than a logged self-termination. The final native
  records are in the thread-cleanup sequence; no fault RIP was captured,
  so the crash's cause remains unknown. The guest allocation's purpose and
  the shutdown decision are still unverified. Both EXE hashes matched;
  the standalone VM fixture, loader build, and native-sync suite passed.
- `BEER_EXIT_RESUME_MAP=1` adds a single-address Linux `PROCMAP_QUERY`
  at the second restore when the post-wait fault observer is enabled.
  In `fh6-resume-map.8rMKrPDY`, the second destinations for workers
  47/48/50 were all inside **one** anonymous private RWX VMA,
  `0x14c300000–0x14d308000` (flags `0x7`, inode `0`), not three
  separate mappings or a file-backed image. A second resume on thread 8
  used that same VMA at 3.082 s, before the three worker observations.
  This is host VMA metadata; it neither identifies who allocated the region
  nor rules out PE code copied into anonymous memory. The visible syscall
  paths still diverged after the restore: thread 47 queried the debug-object
  class, 48 closed handles, and 50 queried QPC, signaled and started the
  helper, then requested self-exit at 168.827 s (status 0). The game EXE hash
  matched, and the loader build and native-sync suite passed. This probe
  did not read the destination bytes or change guest state. Next useful
  evidence is creation/ownership of the VMA or a concrete exception-delivery
  discrepancy on an independent guest fixture; the exit predicate is unknown.
- `BEER_EXIT_RESUME_FAULTS=1` extends the post-wait observer through natural
  faults and the next guest syscall. In `fh6-resume-signals.3azBV9RB` and
  `fh6-second-continue.ZLnKAXom`, all three workers took SIGILL at the
  exact first restored RIP (`img+0x538be20`), then successfully called
  `NtContinue` again. The second restore preserved the worker's ECX and
  stack pointer but sent each worker to a different address outside the
  main PE image. Those addresses also changed across runs. The executable
  image-only byte probe therefore did not capture the second destinations.
  This supersedes the assumption that execution fell through to the nearby
  linear selector: the observed path redirects via exception handling
  first. The shared fault is not unique to the exiting worker. Thread 50
  still started the helper and requested exit at 211.940 s and 161.996 s;
  no shutdown predicate or driving was established. Native-sync passed,
  both EXE hashes matched, and the probe changed no guest state.
- `BEER_EXIT_POST_WAIT_SERVICE=1` observes the first native syscall after a
  traced 250 ms timeout, including successful `NtContinue` calls missed by
  ordinary per-thread logging. All three workers first called `NtContinue`
  and restored the same RIP (`img+0x538be20`), EAX (`1`), EDX (`0`) and
  EFLAGS (`0x10202`), but ECX carried their creation-time inputs `6/1/3`.
  In `fh6-continue-target.SBlvshE5` the live resume windows matched for all
  three workers. The entry bytes do not decode linearly, but the following
  intact `sub ecx` / `je` sequence would select distinct case targets for
  those inputs, including `img+0x538c06c` for `3`. This is stronger evidence
  for role dispatch, not a retired branch trace or proof of the condition
  that starts the helper inside that path. Thread 50 again queried QPC,
  signaled the notification and started the helper, then requested exit at
  200.760 s. Earlier captures hit a teardown SIGSEGV or self-exited at
  161.569 s; all EXE hashes matched. No guest state or timing was modified.
- Fixed the documented `NtFreeVirtualMemory(MEM_DECOMMIT)` zero-size case:
  an exact tracked allocation base decommits the whole reservation, reports
  its size, and remains reserved. The native-loader regression failed before
  the fix and passed afterward; it checks non-base rejection, the reserved
  state, and zeroed pages after recommit. Native-sync and the standalone
  virtual-memory suite also passed. This did not fix the timed FH6 exit:
  `fh6-native-decommit.qOVsMbn2` started the helper at 178.711 s and
  requested exit at 179.577 s, with 75 successful teardown decommits of
  `0xff000` bytes each, no recorded fault, and a matching EXE hash.
- `BEER_EXIT_POST_WAIT_QPC=1` arms a one-shot code snapshot at the next
  successful native clock query after an already traced 250 ms timeout.
  It uses the active syscall RSP and checks at most 192 stack words and 12
  executable candidates. In `fh6-post-wait-qpc.b1QxrCau` and
  `fh6-post-wait-qpc.8lyKABh9`, only the original thread 50 queried QPC
  immediately after the short wait. Both captures contained the candidate
  `img+0x52dd744`, following a call and preceding a counter-like subtraction
  and conversion. The deeper capture found `img+0x538c723` at guest stack
  address `0x94ffd18`, where the established short-wait layout held
  `img+0x538c713`. The subsequent notification trace independently found
  `img+0x538c723` at that same address. This narrows the transition to the
  intervening callback sequence; its bytes do not decode as an ordinary
  linear x64 stream, and stack contents alone do not reveal the predicate.
  Both runs started the helper. The first requested exit at 179.964 s;
  the second faulted during teardown at 205.865 s. EXE hashes matched,
  native-sync passed, and the probe changed no guest return values.
- `fh6-worker-provenance.0u1pP02p` matched the candidate object address to
  each original worker's `NtCreateThreadEx` argument. All three had entry
  `img+0x5369f9c`, creator `img+0x546ca16`, and callback `img+0x538c4e0`.
  The creator had already populated object + `0x10` with `6`, `1`, and `3`
  before starting threads 47, 48, and 50, respectively. Compare by start
  routine and object as well as TID: Beer reused 47 and 48 for unrelated
  threads after the original workers exited. Thread 50 still created the
  helper and requested exit at 198.738 s. In all four complete stack/argument
  comparison runs, the worker carrying `3` also finished the shared wait
  last, so the traces do not separate role from completion order.
- `fh6-shared-event.kuGqkM9h` traced the shared event `0x60000014` and the
  separate notification event `0x60000004`. Thread 49, created with a
  different entry routine and a null argument in the provenance run, began
  a 300 s wait on the shared event. No set or pulse was logged on that
  event before shutdown. Threads 47, 48 and 50 all timed out on it after
  their 250 ms waits. The first recorded set of the separate event came
  from thread 50 immediately after its short wait and before helper creation,
  with `img+0x538c723` among its stack candidates. Thread 50 requested exit
  at 172.697 s. Neither capture identifies the predicate selecting the
  helper path. Both EXE hashes matched; native-sync passed.
- `BEER_EXIT_CALLBACK_ARGS=1` captures 48 inline bytes at the candidate
  callback's `rdi+16` argument only when the expected call sequence is found
  and the candidate target points inside executable main-image code.
  In `fh6-callback-input.30F4Up5X`, the creator-selected waits captured all
  three workers before they blocked. The first DWORD was already `6`, `1`,
  and `3` for threads 47, 48, and 50, respectively. All 48 bytes were identical
  at wait entry and return for each worker and matched the later short-wait
  stack at raw RSP + `0xc8` byte for byte. The callback target's live prologue
  also moves its incoming RCX to RDX and computes RSP + `0x50` in RCX, the
  destination that matches that stack location under the candidate unwind.
  This is evidence for a preexisting callback input, not a timeout-produced
  status or proof that `3` selects shutdown. The three initially unset events
  expired at their own deadlines; thread 50 still took the second QPC/helper
  path and requested exit at 167.108 s. The EXE hash matched; native-sync
  passed and no guest behavior was changed. Keep these opt-in logs private.
- `BEER_EXIT_SHORT_WAIT_STACK=1` additionally captures raw syscall RSP, RBP,
  resume RIP and at most 640 bytes inside the guest stack. The existing
  short-wait probe supplies the rate limit. Keep these opt-in logs private.
  In `fh6-short-stack.7q6cjrej` and `fh6-short-stack.OyCUDvVT`, the candidate
  epilogues at stack offsets `0x10` and `0x40` independently lead to the next
  candidate at `0x70`, putting the caller RSP at raw RSP + `0x78` if these
  frames unwind normally. The caller prologue agrees with the captured RBP
  at raw RSP + `0x178`. At the candidate continuation `img+0x538c713`, the
  two loads would therefore read `[rbp+0xe0]` = 0 for all three workers and
  `[rsp+0x50]` = 6, 1, 3 for threads 47, 48, 50 in **both** runs. The nearby
  delay scalar varied between runs and matched the individual long waits.
  Thread 50 again queried QPC and created the helper in both runs. It then
  requested exit at 169.499 s in the first and the process faulted during
  teardown in the second. An earlier attempt stopped at a 13 s low-RIP
  fault before the comparison. All EXE hashes matched. This identifies a
  stable per-worker value at a plausible continuation, not an executed
  branch or a proven shutdown condition. Native-sync and the native syscall
  frame contract test passed. No wait, authentication, or exit logic changed.
- `BEER_EXIT_SHORT_WAIT_TRACE=1` with `BEER_EXIT_CODE_TRACE=1` now captures
  bounded return snapshots for exact 250 ms relative native single waits.
  In `fh6-short-return.rEHwUZ3n`, threads 47, 48 and 50 all timed out on
  handle `0x60000014` at 9.897, 89.013 and 170.903 s. All five executable
  stack candidates matched in both slot and code bytes across the three
  workers. The innermost candidates resemble a return stub and a wrapper
  that sets EAX to 1; the next candidate, `img+0x538c713`, starts by loading
  frame-local values and is not fully decodable from the snapshot. This
  narrows the trace gap to the continuation after the common wait; it does
  not prove which branch executed. Thread 50 requested exit 0 at 171.853 s.
  The EXE hash matched and the native-sync suite passed.
- `BEER_SYSCALL_TRACE_THREAD` now accepts a comma-separated list and labels
  each syscall with its guest thread ID; it also logs successful performance
  counter outputs for selected threads. The syscall and native-sync tests passed.
  In `fh6-exit-pair.FV0uovEQ`, threads 47, 48 and 50 all timed out, read the
  performance counter, and then timed out on the **same** 250 ms wait. After
  that wait, 47 queried the debug object and closed handles; 48 just closed
  handles. Thread 50 read the counter again (250.3774 ms elapsed at 10 MHz),
  signaled another event, and created the helper at `img+0x546dbe0` at
  203.862 s. Its debug-object query returned the same `STATUS_PORT_NOT_SET`
  as thread 47 but only **after** helper creation. Thread 50 requested exit 0
  at 204.810 s; EXE hash matched. The first observable split is after the
  common short wait, but the trace does not show the branch or operand that
  selected the helper path. No timing or shutdown behavior was changed.
- `BEER_EXIT_CODE_TRACE=1` captures small live instruction windows around
  executable main-image stack candidates. Combine it with
  `BEER_NATIVE_LONG_WAIT_TRACE=1`, `BEER_THREAD_WALK_TRACE_TID=50`, and
  `BEER_SYSCALL_TRACE_THREAD=50` to compare wait returns, the first process
  walks/suspends, and self-termination in a single run. Keep these logs
  private; they contain live guest code bytes. Native-loader and native-sync
  tests passed. This does not alter guest timeouts, registers, or shutdown.
- Intel PT is present, but unprivileged `perf record` is denied on this host
  (`perf_event_paranoid=4`). The fallback records checkpoints and candidate
  code, not the path of retired branches or a verified stack unwind. A
  conditional instruction in a snapshot is not necessarily the exit trigger.
- In `fh6-exit-decision.XRQdHfcb`, both threads 48 and 50 returned
  `STATUS_TIMEOUT` and had byte-identical windows at `img+0x5498842` and
  `img+0x536a069`. The latter follows a direct call; the continuation loads
  a callback from `[rdi+8]` and calls it with `rdi+16`, without first testing
  the returned `eax`. Thread 48 timed out at 99.783 s and did not quit the
  game. Thread 50 timed out at 196.932 s, added a short wait and started a
  helper at 197.183 s, queried the process list and began suspending threads
  at 198.107 s, then requested exit 0 at 198.129 s. EXE hash matched.
- The callback probe checks the instruction pattern and logs the possible
  target using the nonvolatile RDI saved at the syscall boundary. This is a
  candidate, not proof of execution: an intervening wrapper can change RDI.
  It read `img+0x538c4e0` at thread 50's timeout in
  `fh6-exit-callback.9PH72zAe`; the game requested exit 0 about 1.10 s later
  and the EXE hash matched. In `fh6-exit-entry.vePGYN9t`, it read the same
  target at both entry and return for threads 48 and 50. All four callback
  windows were byte-identical. Thread 48 timed out at 105.363 s; thread 50
  timed out at 147.323 s and requested exit 0 at 148.566 s. EXE hash matched.
  The snapshot is not fully decodable as a linear instruction stream. The
  next unknown is the runtime inputs/control flow, not the common wait status
  or the candidate callback pointer at these checkpoints.

## FH6 Linux startup stall and D3D12 OPTIONS19 (2026-12-28)

- Two launches exited on thread 7 with `NtTerminateProcess(self,0x12c)` at
  75–76 s, before creating a game window. The second trace showed the main
  thread stuck in `newfstatat` on an unrelated NTFS/FUSE volume's `Program Files`
  directory. This was the registry's optional Java discovery, distinct from
  the later thread-50 exit. Private traces: `fh6-options19.Zt9g55Jw` and
  `fh6-options19-stat.nYUFU7Jx`.
- Ordinary registry activity no longer scans mounts for Windows Java.
  Discovery is attempted once on an open/create inside HKLM Software JavaSoft,
  including the normalized WOW6432Node path. `BEER_WINDOWS_JAVA_HOME` still
  takes precedence. Software enumeration shows discovered Java keys only
  after the first such access. This does not alter separate font discovery.
  The Win64 registry contract failed on eager registration before the fix;
  it and the full native-loader suite passed afterward.
- D3D12 OPTIONS19 now returns sampler capacities of 2048 and view capacity
  of 1,000,000 rather than success with zero limits. The COM regression
  checks the 40-byte layout, trailing canary and wrong-size rejection; the
  D3D12 suite passed. This does not establish a cause for the later exit.
- The post-fix syscall trace (`fh6-lazy-java.Gtfc5inJ`) had zero probes of
  the blocked directory, returned the corrected OPTIONS19 values at 32.724 s,
  and created the swapchain at 33.961 s. Thread 50 timed out at 148.315 s
  and requested exit 0 at 151.136 s. No game input was sent in that run.
- Without syscall tracing (`fh6-java-untraced.6wxfPCfT`), OPTIONS19 and the
  swapchain appeared at 6.216 and 7.212 s. The Start Game screen responded
  to Enter and advanced to the shrine/car loading screen, but thread 50
  timed out at 143.927 s and the render thread faulted at 145.012 s. The
  fault address equaled its RSP, inside the TEB's reported stack range; the
  old signal dump stopped before it printed stack or instruction bytes.
  Both EXE hashes matched. No interactive driving verified.
- Hardened the optional fault dump to read stack and instruction bytes
  through the kernel instead of dereferencing fault-time pointers. It also
  records the guest thread ID and Linux page-fault context. Native-loader
  tests passed, including readable, inaccessible and cross-page snapshots.
  In the next run's live maps, the previous fault RIP corresponds to the
  `ret` immediately after the syscall in glibc `__syscall_cancel_arch`;
  the previous RSP falls in a writable mapping in those same live maps.
  These are observations from a different process, not proof of the prior
  mapping's permissions at the fault. The repeat (`fh6-fault-snapshot.grtDiURN`)
  timed out at 153.612 s and self-exited at 154.692 s without a SIGSEGV.
  Its EXE hash matched; driving was not verified.

## FH6 sibling event deadlines and post-timeout branch (2026-12-27)

- Creator-selected event tracing now records manual-reset/initial state, all
  finite native single waits (bounded), and pulse/shared-set/final-close
  paths. Loader build and native loader/sync tests passed. No wait, signal,
  or shutdown behavior was changed.
- Three runs established that threads 47, 48 and 50 create separate,
  initially unset manual-reset events and wait at the same candidate return
  addresses (`img+0x5498842` / `img+0x536a069`). All three waits expired at
  their requested deadlines; no set, pulse, reset or close was traced for
  those events during the waits. In the first run the durations were
  3.302, 102.139 and 174.944 s respectively. The first two expirations did
  not end the process; thread 50 requested exit 0 at 180.150 s. This shows
  timeout alone is not unique to the exiting worker. It does not establish
  that Windows normally signals any of these events.
- Thread-47 and thread-50 syscall captures both show a successful
  performance-counter query followed by another 250 ms wait that expires
  on a separate event. Thread 47 closes its startup handles after the debug
  object query. Thread 50 instead signals another event and starts a helper
  at `img+0x546dbe0`. In the final run that helper actually started within the
  same logged millisecond as creation (141.153 s), and thread 50 requested
  exit 0 at 141.912 s. The helper is downstream of the first timeout; it
  cannot explain why the original event wait expired. The sibling-trace run
  ended in a separate SIGSEGV after thread 50's timeout, before a clean-exit
  request was recorded. No gameplay verified; EXE hashes matched. Private
  traces: `fh6-event-lifecycle.XfrBfiXA`, `fh6-short-sibling.VbLj4UNi`,
  `fh6-timeout-helper.YbINEzsV`.
- The retained Windows gameplay recordings do not contain syscall return
  statuses; `windows-match.log` is a Beer run, not a native Windows capture.
  The [Windows wait-capture procedure](docs/fh6-windows-wait-capture.md)
  specifies a no-injection comparison and how to distinguish a different
  wait outcome from a different branch after the timeout. It has not yet
  been run on Windows.

## FH6 GDK and XNetworking stack fixes; timeout unchanged (2026-12-27)

- The previous direct launches used only `runtime-gdk` in `BEER_DLL_PATH`.
  That omitted the standard `runtime` directory and left `ucrtbase.dll`
  unresolved. Use the Manager's search order, `runtime-gdk:runtime`, with
  the existing Steam provider, Xbox settings and default prefix. This
  restored Steam initialization and swapchain creation. Use a byte-safe log
  pipeline: an earlier UTF-8-only logger stopped reading at a guest byte and
  made the run exit on a broken pipe.
- Added opt-in `BEER_FAULT_HOST_STACK=1` with `BEER_FAULT_DUMP_RIP=av` to
  report bounded loader return-address candidates. At 47.620 s, the
  `xgameruntime.dll` probe had a return address immediately after the
  real guest call in `gdk_trace_QueryApiImpl`. After fixing that entry, a
  separate `playfabcore.dll` probe at 40.272 s had a return address after
  the indirect guest call in `xnet_fire`. These were not WinHTTP callback
  frames, despite both faults occurring after PlayFab HTTP responses.
- Both paths now use the saved Windows stack when available, preserve the
  syscall selector, and retain the existing fallback for other callers.
  Each real-thunk stack regression failed before its fix. Loader build,
  native loader/sync, WinHTTP transport and WebSocket tests pass.
- With both fixes, PlayFab login returned HTTP 200 at 46.723 s and neither
  stack fault occurred in that run. Thread 50 still returned `STATUS_TIMEOUT`
  at 134.988 s after the requested 130.657 s, then requested exit 0 at
  135.830 s. The selected event's trace shows creation, but no signal.
  An independent corrected launch before the two fixes timed out at
  127.784 s and self-exited at 128.627 s. The game EXE hash was unchanged;
  gameplay is unverified. The intended producer of that event remains
  unknown. Private traces: `fh6-fault-owner.9fkDSDbF`,
  `fh6-fault-owner-repeat.H1UdA54Q`, `fh6-gdk-query-fixed.MpXi3AJo`,
  `fh6-gdk-xnet-fixed.84z6dyli`.

## FH6 nested WinHTTP callback stack (2026-12-27)

- Rechecking the 50.844 s fault against the actual private stack mapping
  put RSP `0x7ff368656680` at offset `0xff680` in the 1 MiB mapping, above
  its temporarily lowered dispatch cursor `0x7ff368652880`. The old
  `host_call_stack=0` report did not mean it was outside the mapping. The
  fault diagnostic now checks the whole mapping, as the import thunk does.
- Added a native regression that enters WinHTTP through a real nested
  import thunk while a direct guest call has lowered the dispatch cursor.
  It failed before the fix because the notification's RSP was outside its
  TEB bounds. The callback bridge now recognizes live frames above that
  cursor, switches to the saved Windows stack, and never raises the active
  cursor for reentrant imports. Loader build, native loader/sync, WinHTTP
  transport and WebSocket tests pass.
- Live verification is incomplete: the first launch lacked the Xbox runtime
  configuration; two retries with the runtime configured stopped about 1.8 s
  into startup at the previously recorded `img+0x5497a6a` fault, before
  reaching the WinHTTP callbacks or the long wait. The follow-up above
  identified the incomplete runtime search path. All EXE hashes matched.
  Private traces: `fh6-nested-http-dec27.Oe2iRA8o`,
  `fh6-nested-http-matched-dec27.ClYcQQlC`,
  `fh6-nested-http-retry-dec27.qsOncSuM`. The timed exit is still open;
  the expected producer of thread 50's event has not been identified.

## FH6 local-save prompt and fiber provenance (2026-12-27)

- A passive run showed the same actionable **Continuing With Local Save**
  prompt in all four captures (95, 115, 130, 150 s). Thread 50 still returned
  `STATUS_TIMEOUT` at 160.732 s and requested exit at 161.704 s without any
  traced fiber conversion/creation. An additional run exited at 134.323 s
  without those calls. They are therefore not required to trigger the timed
  exit; they may still affect progress after loading starts. Private traces:
  `fh6-fiber-visual-dec27.8tj429sl`, `fh6-fiber-repeat-dec27.3puqf0qx`.
- Added bounded, opt-in `BEER_FIBER_TRACE` for the existing unsupported
  calls; their return values and last-error behavior are unchanged. Native
  loader regression suite passed. In `fh6-confirm-repeat-dec27.x3j7qdpo`,
  guest thread 13 requested `ConvertThreadToFiber` (`img+0x48d5ab4`) and
  `CreateFiber` (`img+0x48d5b25`, entry `img+0x48d5de0`, stack 128 KiB) at
  132.428 s. No switch or callback execution was established. The run
  reached the driving-controls spinner by 140 s, remained there through
  165 s, timed out at 178.266 s and self-exited at 179.112 s.
- The planned one-press comparison did **not** inject input. The first
  attempt faulted at 50.844 s in `xgameruntime.dll+0xf2a17` before any
  capture; the retry never matched the exact prompt in its samples (it
  showed Start Game at 55/70 s and loading at 80 s; source of that transition
  is unverified). Another early fault hit `playfabcore.dll+0xa3f57` at
  43.611 s. Both probed one page below the active TEB limit with RSP outside
  that TEB range. The old diagnostic checked the movable cursor, not the
  entire private stack mapping (see follow-up above). No gameplay confirmed;
  all game EXE hashes matched.

## FH6 startup handoff and late loading I/O (2026-12-27)

- At 4.740 s thread 50 signaled thread 8's startup event (slot 234);
  thread 8's wait succeeded. Thread 50 then waited on its own event (slot
  235 in this run). Thread 48 used the same worker entry and successfully
  signaled its separate acknowledgment. The observed startup handshake is
  not stuck. Thread 8 stayed active but did not reference slot 235 in its
  traced syscalls. Thread 50 timed out after its requested 152.731 s, then
  self-exited at 158.594 s. At 155 s the driving-controls loading screen
  showed the controller artwork and background with the spinner still
  visible; earlier missing artwork was not a stable symptom. No driving
  verified. Private trace: `fh6-event-handoff-dec27.19floie8`.
- Independent loading trace paired 10,367 queued `ReadFile` records with
  successful async worker completions (no unmatched requests); the last
  traced ZIP read was around 136.8 s, last worker completion at 184.532 s,
  and self-exit at 201.913 s. This does not cover all guest I/O or prove
  application-side consumption. The late path rejected `ConvertThreadToFiber`
  and `CreateFiber` and WIC rejected a real 25,526-byte PNG with
  `WINCODEC_ERR_COMPONENTNOTFOUND`. Private trace: `fh6-load-io-dec27.phb3g0wq`.
- WIC now routes stream and filename PNGs through Beer's existing bounded
  8-bit, non-interlaced decoder and reports the PNG container GUID. The
  guest COM fixture failed before the fix and passes afterward, including
  straight alpha, frame lifetime and a truncated-header failure. Native
  loader and synchronization suites pass. Live retry decoded the actual
  PNG as 424x424 at 128.889 s, but still hit thread 50's timeout at 184.429 s
  and self-exited at 185.276 s. The waiter used a different handle in this
  retry, so do not use a fixed handle/slot as identity. The fiber calls
  remain unsupported and are the next observed compatibility gap to
  isolate. Private trace: `fh6-wic-png-repeat-dec27.prs2_t2n`.
- The first PNG validation attempt stopped before reaching that image:
  at 46.114 s `xgameruntime.dll+0xf2a17` probed one page below TEB StackLimit
  despite a fault RSP outside the recorded TEB range. The original private
  stack classification used the movable dispatch cursor (see follow-up
  above). This is separate from the timed exit. Private trace:
  `fh6-wic-png-dec27.gnt9bl8f`. All four launches retained the EXE hash.

## FH6 timed exit: startup event wait measured (2026-12-27)

- At 4.558 s, guest thread 50 created event `0x600003ac` (Beer slot 235),
  signaled a different event, and entered `NtWaitForSingleObject` with a
  copied relative timeout of **157.822 s**. The native wait measured 157.822065 s
  and returned `STATUS_TIMEOUT` at 162.380 s. The guest requested
  `NtTerminateProcess(self, 0)` at 163.542 s, 1.162 s after expiration, after
  the same short waits, file loop and thread cleanup seen previously. The
  selected event had one recorded creation and no `SetEvent` trace in this
  run. Candidate stack addresses were `img+0x5369f9c` / `img+0x5369fc4` at
  creation and `img+0x5498842` / `img+0x536a069` at wait entry.
- Earlier traces show the same long timeout followed by 250/150/350 ms
  timeouts and two successful thread waits; the long requested duration
  varies (~130–206 s in the reviewed captures). Thread 48 also used the
  same candidate wait caller on a different event and timed out at 91.975 s
  without ending the process. The identified delay is requested at startup
  and Beer honors it; it is not the service runtime limit or a fixed
  wall-clock timer. The intended producer/meaning of the thread-50 event
  is still unknown. Do not signal it artificially, change its deadline,
  or suppress teardown. Compare the event's normal lifecycle on Windows
  or trace the real startup work that could release it.
- The game-only visual baseline reached the local-save notice at 115 s and
  the driving-controls loading spinner at 135/160 s, then self-exited at
  171.159 s. The long-wait run still displayed the shrine/car loading screen
  at 145 s. No run here confirmed interactive driving; both diagnostic
  launches left the EXE hash unchanged. Private traces:
  `fh6-visual-dec27.50qk7mng`, `fh6-long-wait-dec27.zogxp_bl`.
- Fixed D3D12 `FORMAT_INFO` and verified its ABI with the Win64 COM test
  (fails before the change, passes after). The first 32 logged live queries
  were formats 10 and 99, both returning one plane; this did not prevent
  self-exit (168.594 s in `fh6-exit-timeline-dec27.o_gv1y6y`). The opt-in
  `BEER_NATIVE_LONG_WAIT_TRACE` records copied finite relative waits of at
  least 30 s, elapsed time, result and candidate stack addresses. Loader,
  native synchronization and D3D12/Vulkan tests passed.

## FH6 fault-context repeats (2026-12-27)

- Two bounded launches with the fault-time RSP/TEB diagnostic enabled reached
  swapchain resize and then requested `NtTerminateProcess(self, 0)` on
  thread 50 after 135.975 s and 149.024 s. The traces show 75 and 76 successful
  stack decommits, respectively. Neither the GDK stack-probe fault nor the
  cleanup kernel trap recurred, so these launches did not exercise the new
  fault diagnostic. Neither run confirmed gameplay. The EXE SHA-256 matched
  before and after each launch; the production mount was not changed.
- Both traces again show unmap, close, close, and two successful protection
  calls immediately before class-5 enumeration on the traced thread. The
  number of file-size queries before that boundary varied (243 vs. 300), so
  shutdown is not tied to a fixed count of those queries. Reported physical
  allocation was below EOF in 60 and 75 queries respectively; that difference
  remains observable, but there is no evidence that it triggered shutdown.
- Private traces: `fh6-fault-context-dec27.QE76sQ4s` and
  `fh6-fault-repeat-dec27.FgzAimFV`. For the consistent clean exit, a
  stage-matched comparison of API outputs before process enumeration is more
  useful than another unchanged baseline run. Keep fault diagnostics enabled
  on future runs in case either intermittent fault recurs.

## FH6 genuine Linux Steam shortcut (2026-12-27)

- Launched the existing shortcut unchanged with the official Linux Steam
  client using its saved session. The client logged a successful sign-in
  before Proton started. The shortcut used Proton 11.0-3, not Experimental.
  Private copy-on-write game storage and a separate Proton prefix kept the
  original installation untouched; one game file was written in the overlay
  and the original EXE hash matched. The Steam Runtime sandbox was not disabled.
- Steam tracked the executable-bearing launch under the official FH6 app ID
  at 04:20:55 and recorded exit code 0 for that tracked PID at 04:21:04.
  No gameplay was confirmed. The later scope timeout applied to the Steam
  client, not the already-exited game launch.
- Proton still logged `steamclient_init_registry: Failed to connect to Steam`
  before the game EXE load, despite the client sign-in. The game later loaded
  native Steam API/client DLLs, but the trace did not capture the game's
  `SteamAPI_Init` return. This rules out simply having no Steam client running
  as a complete explanation of the shortcut failure; it does not distinguish
  an isolation-related bridge problem from a title-specific one. Next use a
  known-working Steam title as a control for that early warning in the same
  runtime setup before attributing it to FH6. No entitlement, app ID, or
  authentication behavior changed. Private trace: `fh6-steam-session-dec27.H68n7lvt`.

## FH6 standalone Proton comparison (2026-12-27)

- Tested Proton Experimental `experimental-11.0-20261221-x86_64` with its
  matching Steam Linux Runtime 4, a separate compatibility prefix, and a
  private copy-on-write overlay of the existing game directory. Proton's
  game-directory write (the executable's `:4` path) stayed in the overlay.
  The original EXE hash matched before and after. The bind/overlay setup did
  not remount the production volume and does not reproduce native NTFS streams.
- Both standalone runs loaded the game, initialized D3D12/Vulkan, loaded
  native `xgameruntime.dll`, and reached `SteamAPI_Init`. Proton's client
  bridge logged `Failed to connect to Steam`; the native Steam client DLL
  loading successfully is not proof of working Steam IPC. The process-traced
  repeat explicitly called `NtTerminateProcess(self, 0)` about 0.135 s after
  the Steam init debug marker. Wrapper wall times were 16.76 s (first prefix
  setup) and 12.84 s. Neither run established gameplay or a matched reason for
  Beer's much later exit. No official Steam client was running, and no FH6
  manifest was found in its configured library.
- The previously reviewed Windows captures resolve the launch-route question:
  the direct EXE with Steam running reached gameplay but was observed exiting
  around 223 s in the Dec 21 run. The genuine Steam non-Steam shortcut reached
  reported gameplay and remained alive longer; Steam tracking observed exit
  around 748 s, with unknown cause. The two Windows routes used the same EXE
  hash and executable-only command line. The closest Proton comparison is
  therefore a genuine non-Steam shortcut launched by a signed-in Linux Steam
  client with Proton enabled (not a standalone Proton invocation or a Steam
  Store app launch). A direct run with that client already running is a useful
  control. Do not infer ownership or copy/invent shortcut IDs or credentials.
  Private traces: `fh6-proton-scope-dec27.jAP6HD0D` and
  `fh6-proton-exit-dec27.3s5FD1HZ`.
- User follow-up: launching from the Windows non-Steam shortcut made the
  official FH6 library entry show Playing. The user already tried the Linux
  Steam shortcut; the official entry did not show Playing there. This is a
  reported difference in app tracking, not an ownership or authentication
  result. The missing Steam connection in the standalone run was in Proton,
  not in Beer, which had a signed-in provider. Next compare existing Steam
  process-tracking records for those shortcut launches, if retained, rather
  than repeating the UI check or changing app identity.
- The retained Linux Steam console log links the FH6 shortcut metadata to
  launch actions on Dec 2 by the same shortcut identifier. At the same times
  (02:17:02 and 02:17:14), the process log attributed FH6/Proton records to
  the official app ID. This distinguishes shortcut launch tracking from
  process attribution. Neither log records the library UI state or establishes
  that these are the exact attempts the user remembers. Do not treat an app ID
  in either log as a license, authentication result, or gameplay evidence.

## FH6 pre-cleanup transition (2026-12-27)

- Four selected-thread traces show the same final sequence before class-5
  process enumeration: file-size operations, section create/map/unmap, two
  successful closes, and two successful `NtProtectVirtualMemory` calls from
  `img+0x5489a5c`. That ordering is stable even though the traced native create
  count ranged from 70 to 189. The only nonzero native statuses on that thread
  between its first create and the first enumeration were the two early
  `STATUS_OBJECT_NAME_NOT_FOUND` returns; no new NTSTATUS failure marks the
  transition. Success statuses do not prove all emulated semantics are correct.
- Added successful protection output scalars to the selected-thread trace,
  replacing direct diagnostic pointer reads with `process_vm_readv`. The
  matched launch showed the last two calls target the same executable `.text`
  page at `img+0x5371000`: RX to RWX, then RWX to RWX. Both predate enumeration;
  they are a repeatable boundary, not proof of what caused it. No guest code or
  shutdown behavior changed.
- The game requested exit 0 on thread 50 after 182.371 s, with 75 logged
  successful decommits, zero logged fault markers, and unchanged EXE SHA-256.
  The mount was not changed. No gameplay confirmed. Private trace:
  `fh6-pre-cleanup-dec27.2rED0RMc`.

## FH6 live disposition and cleanup follow-up (2026-12-27)

- Three bounded launches used the existing provider, installation, and mount.
  The EXE SHA-256 matched before and after each run. The first stopped at
  45.820 s with an access violation in the stack probe at
  `xgameruntime.dll+0xf2a17`; it emitted no selected-thread create records.
  Private trace: `fh6-create-disposition-dec27.QugucUvz`.
- The repeat reached shutdown cleanup, then faulted at 167.163 s, after 93
  successful suspends and during the stack decommit loop. The kernel trap was
  a `ret` with an unreadable stack slot outside the private host-call stack;
  it did not have the earlier futex-wait overwrite signature. This run did
  not capture the faulting RSP or prove it overlapped a decommit. Private
  trace: `fh6-create-repeat-dec27.f2Rlwtka`.
- Added opt-in faulting RSP/guest-stack bounds and successful decommit ranges.
  With those diagnostics, FH6 resized the swapchain, completed 91 decommits
  of `0xff000` bytes, and requested exit 0 on thread 50 after 199.058 s.
  Neither fault appeared. Across the two runs that reached the file loop,
  traced thread 50 used only `FILE_OPEN` and `FILE_CREATE`, not the dispositions
  corrected below. This rules out the corrected result as a fix for the traced
  path, not untraced threads. Cleanup can complete without a crash, and the
  decision to shut down remains unexplained. No gameplay confirmed. Private
  trace: `fh6-cleanup-stack-dec27.5q4IFEUp`.

## Native file create disposition (2026-12-27)

- A disposable-file contract failed on `FILE_OPEN_IF` reopening an existing
  file: Beer returned `FILE_CREATED` in `IO_STATUS_BLOCK.Information`.
  Beer now distinguishes open, exclusive creation, and overwrite using the
  successful host operation. Win32 `OPEN_ALWAYS` and `CREATE_ALWAYS` report
  `ERROR_ALREADY_EXISTS` when appropriate, including for overlapped handles.
- The fixture covers missing paths, collisions, preservation on reopen and EOF
  after overwrite. Native `FILE_SUPERSEDE` still uses the existing approximation;
  no file replacement or allocation policy changed in this work.
- The prior traced FH6 run recorded 245 native create calls but did not log their
  dispositions or returned actions. The selected-thread syscall trace now
  includes those scalars. Reopen and mapping also passed on the disposable
  NTFS image, read-only and read/write. This is a verified compatibility fix,
  not an identified cause of the shutdown. Fixture work did not change the game
  mount; see the live follow-up above.

## FH6 true NTFS stream backing isolated (2026-12-27)

- Created a disposable NTFS image with different unnamed data and a 128 KiB
  named stream. `ntfscat` independently verified the payload. Mounting the
  image via `ntfs-3g` with `streams_interface=windows` exposed the stream as
  a regular file descriptor without the Linux xattr size limit.
- Added opt-in native-loader integration contracts for a disposable mounted
  fixture. Beer opened the stream via the native `GLOBALROOT` volume path,
  reported its correct EOF, created a section, and mapped matching bytes even
  after closing the file handle. Read-only and read/write mounts both passed.
  The writable section test flushed a changed byte and verified it through a
  separate native open. After restoring that byte and unmounting, `ntfscat`
  confirmed that both the named stream and unnamed data matched the originals.
- No production loader behavior, installation files, or game mounts changed.
  The real volume's block device is not readable by the current user, and the
  existing colon-named sidecar must be accounted for in any privileged mount
  comparison. The fixture establishes a backend that works, not that it fixes
  FH6's exit. No FH6 run was made with a different mount configuration.

## FH6 native file allocation metadata (2026-12-27)

- Treat the user's working Windows run of the same installation as the
  compatibility reference; no alternate account is available. The thread-50
  file loop repeatedly queries `FileStandardInformation`. Beer rounded EOF
  to 4 KiB instead of returning allocation independently and always returned one
  link. The native regression failed before the fix on a 7-byte file with
  128 KiB reserved and two hard links. It now passes, including short/null
  buffers, a canary, and directory results. Build, native startup contracts,
  and the syscall/dispatcher tests passed.
- Added size-only diagnostics under the existing per-thread syscall trace.
  With corrected allocation reporting, the same account and installation
  still requested exit 0 on thread 50 after 186.021 s, without either old stack
  probe signature. The game EXE SHA-256 was unchanged. Private trace:
  `fh6-file-standard-dec27.GY2ZEnWb`.
- The class-19 allocation setter is still a no-op. All 240 requests matched a
  preceding successful EOF set on the same handle. All next queries reported
  that EOF, but 59 reported fewer allocated bytes than requested. A disposable
  file on the installation's NTFS mount returned `ENOTSUP` for Linux allocation
  calls (with and without `KEEP_SIZE`); the same probe worked on tmpfs. Do not
  use an EOF-changing fallback to emulate allocation. The mount exposes a real
  stream through xattrs, distinct from Beer's colon-named sidecar. Its size
  probe returned 65536; reading with that capacity returned `E2BIG`. A simple
  xattr copy therefore isn't a reliable stream backend on this mount. Native
  stream backing and allocation fidelity remain open; neither is established
  as the shutdown trigger. No entitlement or termination behavior was changed.

## FH6 timestamped clean-exit follow-up (2026-12-27)

- Matched run with thread-50 syscall, Steam provider and HTTP response tracing:
  enumeration at ~212.352 s (size probe followed by success), first suspend at
  ~212.353 s, and guest-requested exit 0 at ~212.375 s. Service runtime was
  212.647 s. Neither earlier WinHTTP stack-probe signature recurred.
- All six Steam provider calls received transport replies, but the four ticket
  requests were denied by the provider's local ownership check. The last denial
  was at ~200.974 s, 11.4 s before exit. There were 24 HTTP 200 and three HTTP 101
  response records, no observed 401; the last logged response was at ~207.259 s.
  These timings neither prove a launch entitlement nor identify the exit trigger.
- The two `STATUS_OBJECT_NAME_NOT_FOUND` returns immediately before the file
  loop were both for the same native `GLOBALROOT` path ending in the executable's
  `:4` stream. The same spelling then opened successfully 186 times in this run
  and 983 times in the earlier thread-basic trace. The current Linux colon path
  is a literal directory entry, not evidence that Beer opened the NTFS stream
  exposed as `user.4`. This rules out a persistent namespace-resolution failure
  for that path; it does not establish equivalent stream semantics or causality.
  No runtime or game-file changes were made. Private trace:
  `fh6-exit-timeline-dec27.vxll4pmf`.

## FH6 WinHTTP callback stack and shutdown traces (2026-12-27)

- Added bounded, opt-in stack scans for process enumeration and thread suspend
  (`BEER_THREAD_WALK_TRACE_TID`). These report candidate addresses, not an unwind.
  Two attempts stopped before those hooks: `libhttpclient.dll+0x27017` faulted
  while probing from `gs:[0x10]` at 50.475 s and 93.473 s, then recursive UCRT
  probes faulted. Private traces: `fh6-thread-walk-dec27.dfbnTkfr` and
  `fh6-thread-walk-dec27.mjuVSXjx`.
- WinHTTP could invoke a guest notification inline on the private host-call
  stack while the TEB still described the Windows stack. A regression calls
  `WinHttpConnect` through an emitted import thunk and received an RSP outside
  the TEB bounds before the fix. Inline callbacks now reuse the guest-stack
  bridge when an active guest stack is available; ordinary worker callbacks
  run directly. The test also checks notification arguments and nested import
  reentry. The loader build, native startup contracts, WinHTTP transport and
  WebSocket tests passed.
- Two matched live runs resized the swapchain and then self-terminated with
  exit 0 on thread 50 after 150.634 s and 177.051 s, with neither of the prior
  probe signatures. Both emitted identical enumeration and suspend scans.
  Their shared image candidates are already present at enumeration time, before
  any traced suspend. The older mapped-image capture does not decode several
  candidates consistently, so it cannot establish the initiating branch. The
  delayed exit is still unresolved; gameplay is not confirmed. Private traces:
  `fh6-winhttp-stack-dec27.jOkTGxy0`, `fh6-winhttp-stack-repeat-dec27.4lzlATM8`.

## FH6 exits without the worker-stack faults (2026-12-27)

- Disassembly of the captured caller shows it obtaining `ThreadBasicInformation`,
  then taking `StackLimit` and `StackBase` directly from the returned TEB. Live
  thread-50 syscall tracing found the watched host-stack base immediately after
  that query, as the address passed to `NtFreeVirtualMemory(MEM_DECOMMIT)`.
  Beer’s import trampoline was publishing host bounds while an API was in flight.
- Ordinary imports now leave the Windows bounds visible. The existing direct
  FMOD load callback still receives matching bounds while executing on the host
  stack. A regression test exercises the real Win64 thunk and stack switch.
  The TEB-only live run had no bad libc returns; worker 24's decommit now targeted
  its guest stack and succeeded. Four host wait polls then faulted on decommitted
  guest argument arrays. The running-thread suspend implementation can defer
  parking until the host implementation returns.
- Multiple-object waits now snapshot handle arrays before blocking. Alertable
  wait slices reuse a private snapshot; optional wait logging also takes its
  input before blocking. A native test revokes the caller's array page after
  wait registration and then signals the event. Build, `test-input`,
  `test-native-sync` and `test-ki-dispatcher` passed.
- Two runs with both changes reached swapchain creation and requested exit 0
  on thread 50 after 131.594 s and 138.916 s, with no logged host-return trap or
  worker fault. The traced run issued 77 successful suspends before the stack
  cleanup pass. The same pre-suspend sequence (file/section operations, then
  process enumeration) occurs with and without the fixes. Trace upstream of the
  first suspend for the exit trigger; the worker faults were not required.
  Private traces: `fh6-thread-basic-dec27.2gdRtFJN`, `fh6-teb-fix-dec27.GmhC0HrS`,
  `fh6-wait-snapshot-dec27.rFcT2dxh`, `fh6-shutdown-final-dec27.kl9l0Hjj`.

## FH6 worker-stack writer identified (2026-12-27)

- A temporary read-only page watch on Windows thread 24's Beer host-call stack caught
  **thread 50** writing into that page. The fault is at `vcruntime140.dll+0x12769`,
  where `rep stosb` is filling with byte `0xcc`. The recorded registers describe a
  1 MiB fill: the original destination and size were still in `R9` and `R8`, and
  `RDI` was at its final page. The immediate guest caller was `img+0x536d94d`.
  The deliberately induced write fault led to FHE01; it is not the normal exit.
- Removed the page watch. With the normal writable stack, the installed GDK and
  bundled CRT, Steam initialization and Vulkan swapchain creation succeeded. All
  16 sampled words were `0xcc` on each of five affected waiters; a sixth fault
  was outside the sampled path. Thread 50 then called `NtTerminateProcess(self, 0)`
  at 150.926 s. This ties the bad return addresses to the fill, but does not establish
  how the destination was obtained or why the game had entered the exit path.
- The passive `BEER_WAIT_STACK_TID` option (with `BEER_KERNEL_TRAP_TRACE=1`) saw no
  `VirtualQuery` or class-0 `NtQueryVirtualMemory` result covering the watched
  stack base after worker 24 registered it. This does not cover earlier calls,
  queries starting at an interior page, or non-query paths. No game or runtime DLL
  changed. Private traces: `fh6-write-page-dec27.W1a0ojS2` and
  `fh6-stack-query-dec27.1ihRMjuV`.

## FH6 worker-stack overwrite spans at least 128 bytes (2026-12-27)

- Expanded the opt-in shared wait snapshot to 16 words on dedicated host stacks,
  checking mapping bounds and retaining the original four-word fingerprint.
  It still tail-jumps to libc without adding a return slot. Only masks and
  fingerprint equality are reported; no stack contents are logged by the probe.
- In a matching signed-in run, all 16 words had changed on each of five worker
  stacks, starting at the libc return address (offset `0x608` within each page).
  The first four replacement words again matched across workers. The sixth
  return fault was outside this shared wait probe. This is a lower bound on the
  changed span, not proof of a single write, of where it started, or of who wrote it.
- FH6 initialized Steam, created a Vulkan swapchain, and self-terminated with
  code 0 on thread 50 after 130.774 s. Loader build, native sync and exception
  dispatcher tests passed. Private trace: `fh6-wide-wait-dec27.TDMnB7m8`.

## DLL thread notifications no longer reread PE headers (2026-12-27)

- The first native self-write run also hit a separate host fault in
  `guest_dll_notify_thread()` while reading the PE entry RVA through an invalid
  header pointer. The synthetic DLL attached successfully, then GDB confirmed
  the old notification code faulted on its first DOS-header read when the
  fixture made that page inaccessible. The fixture reproduces the dependency
  on live headers, not the cause of the invalid pointer in FH6.
- Beer now caches the entry RVA in `GuestDll` before process attach and uses it
  for thread notifications. The fixture verifies process attach, thread attach,
  and thread detach; both thread notifications run with the header inaccessible.
  Loader build, focused regression, `test-input`, `test-native-sync`, and
  `test-ki-dispatcher` passed.
- After Steam sign-in recovered, a bounded FH6 rerun initialized Steam and
  created a Vulkan swapchain, then called `NtTerminateProcess(self, 0)` on
  thread 50 after 199.274 s. Five worker wait returns again showed the same
  four-word overwrite pattern; another host return fault was unsampled.
  No DLL-thread-notification fault was identified in this run. The provider
  stayed signed in after exit. The writer and its relationship to the exit
  are still unknown. Private trace: `fh6-dll-notify-dec27.iwW2DUGv`.

## FH6 native self-write negative control (2026-12-26) — writer still unknown

- Temporarily counted completed nonempty native self-process copies through Beer's
  `NtWriteVirtualMemory` path, logging only size and status. The matched retry reproduced
  five matching four-word host-stack overwrites plus a sixth return fault, then self-exit0
  on thread 50 after 153.788s. Zero native self-write records. This rules out that wrapper's
  copy as the source in this run, not direct stores or other write APIs. Counter removed.
- First attempt took a different route: thread 50 had an AV in `vcruntime140.dll`, and
  Beer reached `ExitProcess(0xc0000005)` after 182.433s. Separately, at least three workers
  faulted while Beer's `guest_dll_notify_thread` read the PE entry RVA. Matched the emitted
  instruction bytes to the loader binary; this is a secondary fault in that trace, not an
  explanation of the original stack overwrite. No DLL callback behavior changed.
- Logs: `/mnt/hdd2/beer-trace/fh6-{native-write-dec26.RzpGDQmo,native-write-retry.dPSCX0Gp}/`.

## FH6 cross-worker overwrite pattern (2026-12-26) — writer not identified

- Extended the opt-in trap diagnostic to fingerprint the four replacement words when all four
  change, and report only whether the fingerprint matches the first observed replacement. No
  stack bytes or fingerprints are logged, and the wait and exception paths are unchanged.
- In a signed-in Linux run, five workers faulted with four changed words on their respective
  host stacks. All five had the same replacement fingerprint. That supports a common overwrite
  pattern rather than unrelated single-word damage; a fingerprint is not direct write attribution.
  FH6 requested exit code 0 on thread 50 after 146.842s of service runtime.
- Verified that Beer's native process-write wrapper is a candidate to observe, not a demonstrated
  source. The earlier filtered startup trace did not cover that operation through the delayed exit.
  A targeted write trace would only cover mediated writes, not direct stores or other kernel paths.
- Live log: `/mnt/hdd2/beer-trace/fh6-write-shape-dec26.tHDTMYia/run.log`. No recovery workaround.

## FH6 host stack overwrite scope (2026-12-26) — open

- Extended the opt-in same-slot comparison to sample the return address and three adjacent
  stack words, logging only a change mask and whether RSP lies in the current thread's dedicated
  host-call stack. It does not log those words or change the return path.
- Default run: all six reported faults were on dedicated host-call stacks. At all five shared
  futex faults, all four sampled words changed (`0xf`), not just the return address. The game
  requested exit code 0 on thread 50 after 192.946s.
- Same binary with `BEER_THREAD_BLOCK_POOL=0`: same pattern (five of five comparable slots
  changed across all four words, six faults on host-call stacks); the game requested exit code 0
  after 178.499s. Reuse by the thread-block pool is not required for these faults. The writer and
  relationship to termination remain unknown; disabling the pool is not a workaround.
- Build, `test-native-sync`, `test-ki-dispatcher`, editor diagnostics, and scoped diff check passed.
  Logs: `/mnt/hdd2/beer-trace/fh6-{wait-neighbors-dec26.x6gf66E6,fresh-stack-dec26.1nUu65q2}/`.
  No gameplay or compatibility-fix claim.

## FH6 shared-wait entry comparison (2026-12-26) — return-slot change confirmed

- Under `BEER_KERNEL_TRAP_TRACE=1`, the shared futex wait samples the caller's return word and
  stack-slot address in thread-local storage, then tail-jumps to the same libc syscall. Verified
  the emitted instructions preserve the argument registers and do not add another return slot.
  On a matching GP fault, the existing read-only probe compares that same thread's stack slot;
  it logs only the classification. Untraced waits still call libc directly.
- On the same install, three shared futex `ret` faults had the same slot address as at entry on
  their respective threads. All three changed from a canonical user address to a noncanonical
  address between the entry sample and fault handling. A fourth fault at another libc return site
  also had a noncanonical target but was outside the sampled path. This narrows the corruption
  window; it does not identify the writer or prove exactly when in the wait the slot changed.
- This traced run ended in SIGSEGV after 200.181s, with no logged zero-code termination request.
  Earlier runs show the bad slots can also accompany a game-requested exit; causation is still open.
  Build, native synchronization tests, KiUserExceptionDispatcher tests and editor diagnostics passed.
  Log: `/mnt/hdd2/beer-trace/fh6-wait-entry-dec26.SgvVrMe7/`. No recovery or shutdown fix applied.

## FH6 host return-slot probe and wait comparison (2026-12-26) — open

- Extended the opt-in kernel trap trace to probe the interrupted opcode and return slot via
  `process_vm_readv`, without dereferencing either address in the handler. It logs only an address
  classification for the return target and whether RDI equals the loader's global wait futex.
  Kept the existing report cap and preserved errno around the probe. No wait behavior changed.
- Default wait run: all seven general-protection faults hit `ret` with a readable, noncanonical
  return target even under 57-bit addressing. Five were on the global futex used by the multi-object
  wait path. The game still requested exit code 0 on thread 50 after 127.379s of service runtime.
- Same binary with `BEER_WAIT_PER_OBJECT=1` and no global override: three faults again had
  noncanonical return targets, none on the global futex. This run ended in SIGSEGV at 129.613s,
  without the logged zero-code request. Therefore the global wake path is not required for these
  host return faults. This single comparison does not establish what causes either exit mode.
- Build, `test-native-sync`, `test-ki-dispatcher`, editor diagnostics and scoped diff check passed.
  Logs: `/mnt/hdd2/beer-trace/fh6-{ret-slot-dec26.ZgwaUEwt,object-wait-dec26.Rc94tRZh}/`.
  Next: narrow the lifetime of the bad slot across the host-call stack transition; no writer
  identified yet. No gameplay or compatibility-fix claim.

## FH6 single-install host trap isolation (2026-12-26) — delayed exit unresolved

- Five prior runs had clusters of worker-thread access-violation reports just before the game's
  zero-code exit. Matched the bytes to host libc: the recurring site is the `ret` on the error
  path of `syscall()`, not the preceding `errno` store. The second observed site is also `ret`,
  immediately after `syscall`. Several affected workers' registers are consistent with futex waits.
- General exception diagnostics reproduced the host fault, but that run ended with SIGSEGV while
  printing its existing host backtrace at 152.951s; it did not capture the normal zero-code exit.
  This does not prove the backtrace caused that alternate outcome.
- Added `BEER_KERNEL_TRAP_TRACE=1`, capped at 32 kernel-generated SIGSEGV records, logging kernel
  trap metadata before guest exception dispatch without enabling the general host stack unwinder.
  Loader build, editor diagnostics and diff check pass. No exception or termination behavior changed.
- Narrow run: seven x86 general-protection faults (vector 13, error 0): five at libc `syscall()`'s
  error-return instruction and two at the other libc return site. The game then requested the same
  code-0 exit on thread 50; service runtime 206.077s. This establishes real host CPU faults,
  not merely guest exception messages. It does not establish what corrupted the return context or
  whether the worker faults caused the decision to exit. Next: verify return-stack integrity across
  the affected host wait boundary without changing guest behavior. No second game installation needed.
- Logs: `/mnt/hdd2/beer-trace/fh6-{host-trap-dec26.sOQPHPiX,kernel-trap-dec26.z39deXzB}/`.

## FH6 signed-in shutdown timeline (2026-12-26) — delayed exit unresolved

- Reran on Linux with the same signed-in settings, timestamping existing provider, HTTP and timer
  diagnostics against one monotonic collector clock. Service runtime 172.309s; the game again called
  `NtTerminateProcess(self, 0)` on thread 50. All six provider replies arrived in 49–188µs.
- Four Steam ticket requests were denied locally by the provider's existing entitlement check;
  signed-in identity initialization is a separate operation. The final denial preceded self-exit
  by ~22.7s. The last HTTP response record preceded exit by ~8.6s; 25 HTTP 200s, three 101s,
  no 401s or completed Forza-host response found. These observations do not identify a trigger.
- The two closest observed timer callbacks both completed ~1.5s before exit. Both objects were
  rearmed for about 3s and had not fired again at exit. This does not exclude indirect effects
  or waits outside the traced timer APIs. Collector times are log receipt times, not guest event timestamps.
- Raw log and allowlisted timeline: `/mnt/hdd2/beer-trace/fh6-timeline-dec26.zmtk3sav/`.
  No runtime changes. A legitimately entitled session would let us compare the ticket outcome;
  the existing setup cannot isolate it from other differences in the launch context.

## FH6 signed-in Linux retest (2026-12-26) — delayed exit reproduced

- Confirmed the running Beer Steam provider reported `signed_in` over its local status socket.
  Kept official Steam mode, real provider visibility, native Xbox services and the same default
  prefix/game directory. No broad API tracing, token proxy or behavior changes in this run.
- Steam API initialization returned OK and the game reached swapchain creation. The earlier
  signed-out startup failure did not recur. The game requested `NtTerminateProcess(self, 0)` on
  thread 50 after 126.689s of service runtime, before the 340s cap; peak memory was 2.8G.
- All six provider calls got transport replies (30–213µs). The four auth-ticket calls still
  returned ownership denial. Observed 25 HTTP 200 and three HTTP 101 response records, no 401,
  and no completed Forza-host response found. An observed HTTP 401 is not necessary for the
  delayed exit in Beer; these data do not establish why it exits or prove online authentication.
- Log: `/mnt/hdd2/beer-trace/fh6-signed-in-dec26.eL6D6DQ5/run.log`. No gameplay confirmation,
  loader code change or bypass. The earlier sign-in prerequisite is now resolved.

## FH6 offline Windows log correlation (2026-12-26) — delayed exit unresolved

- Read the mounted Windows Steam process log from Linux and matched the executable and both PIDs
  to the Dec 21 archive. Final tracking records report exit code 0 for direct PID 432 at 17:50:50
  local (~223s after process start), and for shortcut PID 10256 at 17:46:52 (~748s after start).
  These are Steam's whole-second observation times, not exact kernel exit timestamps. The direct
  record falls inside the previously observed 186.1–239.7s window. The shortcut exit cause and
  whether the user quit then are unknown; the log does not identify the caller for either exit.
- Read only launch metadata from the existing Windows Steam shortcut databases. Both matching entries
  configure Start In to the executable's directory, with no extra launch options. Beer already uses
  that host directory for its baseline. This verifies the saved settings, not either Windows process's
  live working directory or environment. No shortcut IDs or credentials were retained in the notes.
- Current Beer control and filtered startup-API runs exited at 4.051s and 3.148s, respectively, with
  guest status `0xffffffff` (host status 255) after `SteamInternal_SteamAPI_Init` reported provider
  initialization failure. The provider replied `not signed in to Steam`; a separate read-only IPC
  check confirmed `signed_out`. This is a different path from the previous delayed exit with code 0.
  The traced run's one `SetCurrentDirectoryA` succeeded; its `RtlGetCurrentDirectory_U` and
  `GetCurrentDirectoryW` returned 90 bytes and 45 UTF-16 code units respectively. That establishes
  those calls succeeded, not the path contents or agreement with the PEB after the setter.
  Logs: `/mnt/hdd2/beer-trace/fh6-linux-dec26.UiVGd3rV/`.
- No loader or game changes. A normal Beer Steam sign-in on Linux is needed for another matched
  late-stage run; the mounted Windows logs do not establish why the delayed zero-code exit occurs.

## Ulaa browser startup (2026-12-22) — window-station isolation missing

- Ulaa launches its Crashpad child with six inherited guest objects and reaches the main browser DLL. No browser-specific code or sandbox-disabling flags were used.
- The browser then calls `CreateWindowStationW` to initialize its sandbox. Beer now resolves both ANSI and Unicode exports and returns `ERROR_NOT_SUPPORTED` without creating a handle. The browser stops at `chrome.dll+0x146609f` after that error, rather than calling through a null delay import. No window opened.
- Native and WoW32 `CreateProcessA/W` no longer silently ignore alternate `STARTUPINFO.lpDesktop` assignments. The implicit desktop and explicit `Default` / `WinSta0\Default` remain supported.
- Continuing with protections intact requires a window-station and desktop backend that actually isolates GUI objects, enforces access, and attaches children to the requested desktop before they run. Allocating a synthetic handle alone does not provide those guarantees.
- Verified with `make -j5 loader test-input`, `git diff --check`, and a fresh-profile launch. Live diagnostics: `/tmp/beer-desktop-final.FsoL4H/live.log`.

## FH6 Windows launch comparison and GDK A/B (2026-12-21) — exit unresolved

- Validated the Windows comparison archive. With Steam running, the direct EXE (`explorer.exe` parent)
  reportedly reached gameplay, was last seen at 186.1s and was absent by 239.7s. Exact exit time,
  code and mechanism were not captured. The existing non-Steam shortcut (`steam.exe` parent) retained
  the same process through 625.1s; this is not proof of continuous gameplay or online success.
- Same executable hash and executable-only command line. All eight compared module records match
  across the Windows routes, including both WINMM images. The snapshots were not stage-matched.
  Working directory, target environment and Steam/GDK/HTTP API outcomes were not captured. Parentage
  is an observed launch-route difference, not proof of causation.
- Beer’s installed Microsoft GDK runtime was 10.0.26100.9656; both Windows routes used 10.0.26100.9696.
  Verified the newer runtime’s exact SHA-256 on the mounted Windows System32 volume (`b35913ae…CF2`).
  Ran the current loader twice against the matching EXE, changing only the GDK DLL search override.
  Kept official Beer Steam mode/client visibility, native Xbox settings and the Manager’s default prefix.
  Both runs loaded the intended DLL via `SEARCH_SYSTEM32` and logged successful process attach.
- Installed runtime: 199.190s; Windows-matching runtime: 154.850s. Both requested
  `NtTerminateProcess(self, 0)` on thread 50. All eight/seven observed provider requests got transport
  replies (33–222/40–230µs); these are not auth success. Detailed HTTP tracing was off. One run per
  variant does not establish a timing effect, but the exact runtime update alone did not fix the exit.
  Logs and input hashes: `/mnt/hdd2/beer-trace/fh6-gdk-dec21.jqBndk9X/`. Temporary override removed;
  installed DLL unchanged. No loader, ownership, authentication or shutdown behavior changed.
- Next comparison: capture exact Windows direct exit status/time and match the real working directory
  and observable startup settings between routes before testing another compatibility hypothesis.
  Do not infer a Windows self-exit or treat a fabricated parent/shortcut identity as a valid test.

## FH6 native process-query ABI repair (2026-12-12) — exit unresolved

- User requested reverse engineering of incorrectly supplied runtime values. Audited actual Windows API
  boundary/ABI only; no app-local protection-module inspection, ownership bypass or shutdown suppression.
  Rejected another audit's invented IsBeingDebugged field in PROCESS_BASIC_INFORMATION and repeated
  STARTUPINFO layout allegations. Actual PBI is48 bytes with PID32/parent40; no debug or time fields.
- Prior process traces show class0 heavily exercised:589/711 calls, all length48/status0. Class37 image
  information has a separate demonstrably suspicious Machine offset20 (actual48), but no observed calls;
  not changed or presented as FH6 cause. Focused on the actual class0 Win64 boundary instead.
- New test-native-process-basic-abi includes actual loader wrapper, independent48-byte structure/canaries,
  real PID/parent, fake PEB, and a legal SysV process_vm_readv wrapper that performs the real probe then
  clobbers XMM6..15. Correct five-argument Win64 home-space/stack call captures registers immediately.
  Negative O0 AND O2 runs fail XMM preservation in normal/no-return-pointer/short-buffer cases while
  data/status/length/bounds/last_error checks pass. Log fh6-process-basic-abi-negative-dec12.log.
- Smallest repair: matching forward declaration and definition of impl_NtQueryInformationProcess gain
  target(sse2), preserving Windows nonvolatile SIMD across host calls under global noSSE compilation.
  No body/output/debug-class/termination behavior changes. Independent main O0/O2 regressions, main
  build and full test-input PASS; whitespace checks PASS. Adversary proves ABI exposure, not that every
  real libc invocation clobbers these registers. Focused fixture covers class0 only.
- Scoped live /mnt/hdd2/beer-trace/fh6-process-basic-dec12.log still self-exits157.931s, thread50/code0,
  memory peak2.7G. Corrected wrapper exercised585 successful class0 calls. Eight provider replies28..113us.
  HTTP response records66x200/6x101/12x401 (may duplicate each request); no causal conclusion from401 alone.
- This is a proven compatibility/ABI fix on an exercised surface, but insufficient to resolve FH6 shutdown.
  No gameplay claim. Need actual Windows comparison of provided API/launch context, not guessed IDs,
  fabricated parents or modifying debug/protection decisions. Original shortcut contrast remains open.

## FH6 standard-handle contract repair (2026-12-12) — exit unresolved

- Launch API audit initially alleged STARTUPINFO64 size96/shifted fields: independently rejected.
  Actual Windows x64 structure is104 bytes, wShowWindow64, handles80/88/96; existing offsets correct.
  A subsequent audit also incorrectly called SetStdHandle/NtQueryInformationProcess absent: both exist.
  Verify source and derive ABI layouts independently rather than trusting audit conclusions.
- Concrete generic defect: SetStdHandle returned success without storing anything; GetStdHandle always
  returned fixed pseudo-handles. Added actual included-loader test-standard-handles BEFORE repair;
  O0 failed first set/get round-trip assertion, core dumps disabled. Negative reproduction log:
  /mnt/hdd2/beer-trace/fh6-standard-handles-negative-dec12.log.
- Fixed three independent process standard-handle slots. Pre-PEB storage defaults to existing pseudo-handles;
  once ProcessParameters exists, its StandardInput/Output/Error fields are authoritative. Set accepts arbitrary
  values including NULL/INVALID_HANDLE_VALUE without validation or closing. Invalid selectors fail/error87
  without mutation. Shared wrapper mutex plus local target(sse2) preserves Win64 nonvolatile XMM registers.
  GetStartupInfo original snapshot/layout and actual I/O routing remain unchanged.
- Actual-wrapper O0/O2 regressions PASS: independent slots, arbitrary values, errors, pre-PEB propagation,
  fake PEB/direct sequential writes/pointer replacement, startup bounds, adversarial XMM6..15 clobbering,
  6000 concurrent wrapper updates each. Unsynchronized raw guest writes not made race-safe; complete PEB
  setup lifecycle not exercised by focused fixture. Main independent tests/build and full test-input PASS,
  MangoHud disabled. Whitespace checks PASS.
- Scoped FH6 run138.548s, memory peak2.5G, NtTerminateProcess(self,0)/thread50 unchanged:
  /mnt/hdd2/beer-trace/fh6-standard-handles-dec12.log. Six provider replies29..133us, all transport replies.
  Response diagnostics show58 status200, six101, six401 records (not necessarily unique requests).
  Repair is a proven generic compatibility fix, NOT a proven FH6 cause/fix. No gameplay claim or alteration
  to ownership/authentication/termination. Windows genuine shortcut launch contrast still unresolved.

## FH6 named-pipe evidence (2026-12-11) — exit unresolved

- Added exact cached BEER_PIPE_QUERY_TRACE=1 around all 27 returns of six existing named-pipe
  create/connect/wait/open/peek/disconnect implementations. Fixed labels and numeric API scalars only;
  preserves errno/g_last_error, no names, paths, payloads or pipe behavior/scheduling changes.
- Independently reran test-pipe-query-trace: helper opt-in/cache/privacy/error tests and actual-wrapper
  synthetic local-pipe success/failure tests PASS at O0/O2. Async worker races/resource exhaustion remain
  untested. Main build, whitespace checks and editor diagnostics PASS.
- Restarted ordinary beer-steam serve because provider was absent; checked only its signed_in state field.
  Kept official Steam mode, optional real-provider process visibility, current Manager default prefix,
  native GDK and normal ownership/authentication/termination decisions unchanged.
- Scoped live run /mnt/hdd2/beer-trace/fh6-pipe-query-dec11.log ended after194.196s, exit0,
  NtTerminateProcess(self,0) on thread50, memory peak3.1G. Zero PIPE-QUERY records: none of the six hooked
  operations observed in this run, not proof that every possible IPC path is absent.
- Eight provider requests all replied37..168us (game_session, games_played, six auth_ticket); no measured
  provider transport timeout. Matching reply is not authentication success; active is a cached state.
- No401 records were logged, but detailed HTTP request diagnostics were not enabled for this run:
  do NOT conclude service401 responses disappeared. No causal compatibility fix or gameplay claim.
  Named-pipe speculation is unsupported by this observation; genuine Windows shortcut launch context
  remains the strongest unresolved behavioral contrast. Do not modify dormant pipe behavior as an FH6 fix.

## FH6 Steam IPC timing / native process visibility (2026-12-10) — OPEN

- Resolved previous full-suite crash: native negative test decommits an untracked stack address; legacy
  beer_virtual_free host fallback accepted private writable mappings and MADV_DONTNEED discarded its live
  stack/return addresses. Independently reproduced in GDB with ASLR ON. With default GDB ASLR OFF the stack
  is above Beer's Windows user-address ceiling and class5 size probe instead returns ACCESS_VIOLATION: that
  assertion was a debugger artifact, not proof the native snapshot implementation was broken.
- Added beer_virtual_free_tracked backend path with ownership validation and decommit under the same lock;
  NT decommit uses it. Win32 legacy host-heap fallback unchanged (still broader than positive heap ownership;
  not globally repaired). New backend tests reject stack/untracked anonymous mappings without modification,
  retain tracked decommit/recommit/release. Existing actual native negative test now passes. Full test-input
  PASS with MANGOHUD=0 DISABLE_MANGOHUD=1, including native ABI/unwind/SEH tests. No FH6 crash-fix claim.
- Added exact opt-in BEER_STEAM_SESSION_TRACE=1 around actual provider requests: fixed op label, monotonic
  elapsed_us, matching transport-reply boolean and cached pre-reply active boolean only. No raw fields,
  replies, identity, persona, tickets or errors. A matching reply is NOT authenticated success. Fixture
  platform/beer_steam_session_trace_test.c includes actual source with synthetic sockets; enabled/disabled
  passes main verification; agent O0/O2/sanitizers/failure-clock/output tests pass. No request behavior changes.
- First timed run174.648s self0/thread50, six Forza401s; /mnt/hdd2/beer-trace/fh6-session-timing-dec10.log.
  Eight requests all replied31..192us (game_session, games_played, six auth_ticket). No provider transport
  timeouts. Thus sequential30s IPC timeout hypothesis is unsupported in this run. Cached active is not a
  live CM status proof. RunningSteam/valid handle does NOT imply logged-in: do not adopt Explore's false
  invariant. Unix socket EOF on peer close does not require waiting the receive timeout either.
- Added exact BEER_PROCESS_QUERY_TRACE=1: fixed operations and numeric class/PID-if-known/capacity/result/
  last_error only. No names/paths/commandlines/output strings or extra identity/provider lookups.
  test-process-query-trace O0/O2 helper-only privacy/cache/error PASS, agent sanitizer PASS; not actual hook
  integration test. Live /mnt/hdd2/beer-trace/fh6-process-query-dec10.log self-exits160.114s/five Forza401.
  Native system process queries ARE heavily exercised; returned successful snapshots and normal short-buffer
  probes. No hooked module/full-image-name queries observed; only one OpenProcess. Do not fix hypothetical
  native-provider PE module-path queries as a proven FH6 cause. Class42 unavailable repeats; do not infer
  shutdown cause from it or alter protection/debug decisions.
- Concrete visibility inconsistency: optional real provider steam.exe entry previously added ONLY in Toolhelp,
  not native SystemProcessInformation. Moved existing opt-in entry to shared collector; same actual SO_PEERCRED
  provider PID, existing ppid1 policy preserved, duplicate prevention. Does not fabricate game parent/shortcut
  identity, PE image metadata, launch IDs or entitlement. Native snapshots now honor same user visibility setting.
- New test-provider-process-snapshot uses private XDG runtime + child Unix listener, never real provider;
  actual Toolhelp/native APIs verify SO_PEERCRED childPID/name/exactly-once and enabled/disabled/missing modes.
  All three PASS. Main builds PASS; full test-input plus diagnostic tests PASS again after final changes.
- Fixed-visibility live run194.365s, same NtTerminateProcess(self,0)/thread50, five Forza401s:
  /mnt/hdd2/beer-trace/fh6-provider-snapshot-dec10.log.434 native system queries, two Toolhelp snapshots,
  no module/full-image-name trace. Nine provider requests all replied31..117us. Visibility inconsistency alone
  is NOT sufficient explanation. No safe causal next fix established. Windows genuine shortcut launch contrast
  remains unresolved; don't interpret narrow generic fixes as reproducing its actual launch context.

## FH6 PEB/environment synchronization fix tested (2026-12-10) — exit unresolved

- Reproduced stale PEB using a CPU-only actual-wrapper regression BEFORE implementation: successful
  SetEnvironmentVariableA("synthetic fixture","first") updated API views but PEB scan failed assertion.
  Negative log /mnt/hdd2/beer-trace/fh6-peb-negative-dec10.log. No game/protection code needed.
- Fixed generic environment setters: construct prospective UTF-16 block before host mutation, abandon on
  preparation/commit failure, publish ProcessParameters.Environment only after successful host update,
  release previous live block while holding FastPebLock plus host environment mutex. A/W lookup, bulk and
  expand wrappers use same locks. Caller-owned bulk snapshots remain independent; raw cached PEB pointers
  without the PEB lock are NOT promised safe across mutation. Startup before PEB retains host-only behavior.
  Local target(sse2) allows the Win64 wrappers to preserve nonvolatile SIMD across host calls.
- Preparation deliberately follows existing exact POSIX setenv/unsetenv matching, including duplicate exact
  names; this change does not fix pre-existing case-insensitive setter policy or non-ASCII conversion limits.
  Native host environ users outside these wrappers remain outside this synchronization guarantee.
- Added test-peb-environment: actual A/W setters, API/bulk/PEB agreement, empty/delete/invalid, retained W
  snapshot, all three preparation allocation failures, two deletion failures, host commit failure, pre-PEB
  calls,400 recursive locked updates and400 competing wrapper updates with lock-only PEB inspections.
  O0/O2 under loader no-SSE flags PASS. Extended standalone helper tests cover duplicates/case/prefix/
  absent delete/empty insert; ASan+UBSan+leak detection PASS. No adversarial XMM-clobber test added here.
- First fixed live run self-exited176.459s, five Forza401s, same NtTerminateProcess(self,0)/thread50;
  /mnt/hdd2/beer-trace/fh6-peb-sync-dec10.log.18 wide bulk reads retain prior0x3→0x7 masks.
- Added allowlisted setter metadata to BEER_STEAM_LAUNCH_TRACE: canonical fixed name, delete boolean,
  peb_updated, return/error/caller only. Captures canonical name before previous PEB reclamation, so inputs
  aliasing old block are not accessed by diagnostics afterwards. No values/credential data emitted.
  Actual-wrapper privacy/error tests O0/O2 PASS, including nonallowlisted setters and wide deletion.
- Second fixed live run136.458s, four Forza401s, same self0/thread50;
  /mnt/hdd2/beer-trace/fh6-peb-setter-dec10.log. Actual setters SteamAppId, SteamGameId AND
  SteamOverlayGameId all return1/error0/peb_updated1. Thus corrected path IS exercised, but stale PEB
  environment alone does not explain shutdown. Do not retry by inventing alternate Steam values.
- Main loader builds and focused regressions pass. Broader make test-input DID NOT PASS: embedded
  test-native-loader execution segfaulted. GDB retry with MangoHud disabled instead reaches assertion in
  native_process_snapshot_contract_test, NtQuerySystemInformation class5 size probe (currently2257).
  No demonstrated connection to these environment changes; NOT classified as pre-existing or fixed.
  Logs /mnt/hdd2/beer-trace/fh6-peb-final-regressions-dec10.log and fh6-peb-native-gdb-dec10.log.
- Windows non-Steam launch surviving remains strongest behavioral contrast. Neither metadata fallback nor
  synced PEB proves Beer reproduces its genuine launch context. Ownership/auth/termination remain unchanged;
  no FH6 gameplay fix. Next work should audit actual Beer Steam client/session lifecycle or measured process
  contract failures, not suppress timers/exits, force an owned state, or chase PEB inconsistency again.

## FH6 delayed-exit timing and bulk environment evidence (2026-12-10) — OPEN

- User clarifies native Linux Steam launch fails; continue with local evidence. Windows direct launch also
  exits later, whereas its Steam non-Steam shortcut survives. Faster Windows loading may explain reaching
  gameplay before direct-launch exit. Do not equate reaching gameplay with surviving the delayed exit.
- Added opt-in BEER_TIMER_SCHEDULE_TRACE=1 around actual threadpool/queue timer create, arm, disarm,
  callback, wait and close operations. Fixed labels, monotonic elapsed nanoseconds, opaque object identity,
  delay/period and callback presence only; no callback address, context, guest strings or credentials.
  Preserves errno/g_last_error. No timer scheduling, lifetime, struct or API-output changes.
  test-timer-schedule-trace passes O0/O2; helper-only privacy/opt-in/error tests, NOT timer integration tests.
- Main build and first scoped live run pass through normal startup, then self-terminate at200.439s,
  NtTerminateProcess(self,0), thread50; seven Forza401s. Log /mnt/hdd2/beer-trace/fh6-timer-schedule.log.
  83 matched callback starts (72 threadpool +11 queue); none >1ms early against recorded arm delays.
  Six long arms (two each300s,1200s,5400s) remain pending. No evidence that these timers expire early.
  This does NOT rule out other waits, guest polling, separate watchdogs or timer lifecycle bugs.
- Extended BEER_STEAM_LAUNCH_TRACE to GetEnvironmentStringsA/W and initial PEB block construction.
  Logs fixed surface, success, allowlist presence/nonempty bitmasks, caller; never environment values or
  arbitrary names. Bits0..8: SteamAppId, SteamGameId, SteamOverlayGameId, SteamClientLaunch, SteamEnv,
  SteamPath, SteamAppUser, SteamUser, SteamClientLaunchType. Host construction input only: no guest block
  scanning. PEB construction trace does not establish that the guest later reads that block.
- Included-loader test-steam-launch-trace passes O0/O2 with actual A/W bulk wrappers, unchanged synthetic
  payloads, privacy, empty/present masks, invalid surface and errno/last-error checks. PEB helper tested
  directly, not full setup_teb_peb. Main build and editor diagnostics pass. No broad API/string trace used.
- Second scoped run181.512s, same self0/thread50, six Forza401s:
  /mnt/hdd2/beer-trace/fh6-bulk-launch-dec10.log. Initial PEB and first six wide-block requests mask0x3;
  later twelve wide-block requests mask0x7. Thus bulk environment APIs ARE exercised, and the allowlisted
  SteamOverlayGameId variable becomes nonempty during execution. No allowlisted per-variable queries.
  Source search finds no Beer startup assignment of SteamOverlayGameId; exact mutation caller not traced.
  77 matched callback starts (60 threadpool +17 queue), none >1ms early; same long arms pending at exit.
- Concrete generic consistency gap for follow-up: SetEnvironmentVariableA/W changes host environ, whereas
  ProcessParameters.Environment is constructed once in setup_teb_peb and is not refreshed. Initial AppId
  fallback precedes setup, so initial IDs ARE in the PEB (not a startup-order bug). A later environment change
  can leave PEB versus bulk API views different. Not yet regression-tested/fixed or proven causal to FH6;
  do not infer direct PEB consumption, invent Steam variable values, or change identity/authentication.
- Next bounded work: actual-wrapper synthetic regression for PEB/environment synchronization, verified
  Windows contract and safe publication/lifetime before any fix; optionally allowlisted setter metadata to
  identify mutation timing. Existing timer trace does not justify changing countdowns or suppressing exit.
  No gameplay fix claimed; Forza401-to-exit causation remains unproven.

## FH6 resumed launch-context isolation (2026-12-10) — still OPEN

- Rebuilt current dirty tree without changing unrelated work. Established-settings baseline self-exited185s,
  six Forza401s. Executable SHA256 still matches Windows reference37bc38ca...090ae4f.
  Log `/mnt/hdd2/beer-trace/fh6-resume-dec10.log`.
- Source-verified Beer provider has owned-app games_played reporting, but no non-Steam shortcut launch operation
  in that path. Reporting games_played is NOT equivalent to launching a Steam shortcut. Process visibility
  exposes the real provider PID as steam.exe, not a Steam-created guest parent/client launch context.
  Do not remove entitlement gates from existing app/ticket/matchmaking operations to simulate a shortcut.
- Added opt-in BEER_STEAM_LAUNCH_TRACE=1: allowlisted canonical Steam environment variable names only,
  presence/length/return/error/caller metadata; never values, user names, paths or arbitrary queried names.
  Startup records existing-vs-fallback provenance; environment origin is not authenticated Steam provenance.
  Included-loader test-steam-launch-trace passes O0/O2: privacy, absent/empty, case variants, A/W probes,
  guard buffers, errors, original environment retention and cached opt-in. Existing Steam init tests pass.
- Traced run self-exited144s with five Forza401s. Both SteamAppId and SteamGameId were initially absent
  and populated from application metadata. No allowlisted GetEnvironmentVariableA/W queries observed.
  This does NOT rule out bulk GetEnvironmentStrings/PEB/native-runtime environment access.
  Log `/mnt/hdd2/beer-trace/fh6-launch-trace-dec10.log`.
- Native Linux Steam executable is installed but client is not running. Read-only inspection found one local
  shortcut database and no FH6 matching shortcut. No native Steam client was started, shortcut added, session
  changed or app identity fabricated. Windows shortcut identity/environment remain uncollected; cannot
  honestly claim the Windows launch context is reproduced by existing Beer flags.
- No guest/module patch, ownership override or authentication-success substitution added. Latest main build,
  focused launch/init tests and scoped diff checks pass; gameplay remains unresolved. Next decisive comparison
  requires actual Steam shortcut context rather than guessed environment IDs or another unrelated API fix.

## FH6 Windows evidence (2026-12-07) — launch route is the strongest new lead

- Reviewed user archive FH6-Windows-results-20261206.zip without extracting binaries or credentials.
  Same installation and Steam/Xbox accounts reported; Steam account does not own app2483190.
- Windows direct EXE with Steam running ALSO eventually closes. Run02 captured actual gameplay at
 17:44:46 after17:41:27 launch, then process absent17:45:59. Thus direct Windows is not a sustained
  working reference, but it did reach gameplay; Beer reaching only loading remains a separate difference.
- Existing Steam non-Steam shortcut targets the same EXE with no arguments; parent metadata is steam.exe.
  User confirmed gameplay; same process retained414.1s after launch. This verifies process retention,
  not independently measured five-minute continuous gameplay. Online features were not tested.
- Loaded GDK runtime10.0.26100.9656 matches Beer's exact SHA256. Six shared important module hashes/paths
  match between Windows direct and shortcut routes, including app-local steam_api64 and Steam-directory
  steamclient64. Only Windows.UI.dll differs in the compared gameplay module snapshots; not causal evidence.
- No Steam ticket results, GDK token/signature metadata, HTTP status/retry chronology, or launch-environment
  values collected. Do NOT infer shortcut SteamAppId/SteamGameId values or successful ticket issuance.
  Xbox app package updated between baselines (timing unknown), a possible uncontrolled variable.
  Windows remote-clock probes report5.5h offset; shortcut route nevertheless worked. No clock adjustment made.
- Revised priority: legitimate Steam non-Steam launch context (environment, working directory, parent/client
  connection) ahead of more unrelated HTTP/GDK fixes. Mere steam.exe process visibility is NOT equivalent
  to being launched by Steam. Current loader fills absent SteamAppId/SteamGameId from application metadata;
  official facade routing is also not proof of matching Windows local-module/client dispatch.
- Ownership failure and empty signatures remain unproven causes; Windows same-account shortcut success
  weakens any claim that ownership alone necessarily prevents gameplay. No entitlement override, fabricated
  shortcut identity, local-wrapper patch or code behavior change made from this evidence.

## FH6 response/cookie/protocol isolation (2026-12-06) — still OPEN

- Implemented documented WinHttpQueryHeaders SYSTEMTIME output: 16-byte UTC calendar, date validation,
  truthful errors and unchanged outputs/index on failure. Old implementation fails new regression.
  Added metadata-only response-query tracing; actual FH6 uses text status/content-length/raw-CRLF queries,
  all succeed after normal insufficient-buffer probes. No SYSTEMTIME queries observed: fix unrelated here.
- Added opt-in response-hop/header-category tracing: status and allowlisted field names/lengths only,
  fixed challenge scheme names, never values/URLs/body. Retry182s observed32 HTTP200,3 WebSocket101,
  six direct Forza401 with zero-byte bodies and no WWW-Authenticate/Location. No redirect in that run.
  Two Set-Cookie headers came from sisu.xboxlive.com. No server error body available to classify.
  Logs `/mnt/hdd2/beer-trace/fh6-response-query.log`, `fh6-response-hops-retry.log` in that directory.
- Rejected speculative audit asserting curl concatenates redirect bodies: actual loopback100->302(body)
  ->200 returns ONLY final body with current implementation. Do not add guessed resets or treat HTTP401
  as WinHTTP transport failure. Header query completion is synchronous even on async sessions.
- Implemented memory-only per-session CURLSH cookie cache with dedicated locks and retained-parent lifetime.
  SDK-correct DISABLE_FEATURE option63/cookie bit1 (NOT83/bit29). Request cookie disable prevents automatic
  sending/storage; manual cookies remain allowed. Session/path/domain/secure/expiry/isolation/redirect/async
  and parent-close tests pass; agent O2/ASan+UBSan/leaks and20 repetitions pass. Curl matching/order is not
  claimed RFC2109-identical; manual pairs remain request-local and follow jar pairs. No disk cookie storage.
  Actual cookie-corrected run185s still five Forza401s/self shutdown, two received cookies, no disable calls.
  Log `/mnt/hdd2/beer-trace/fh6-session-cookies.log`. Missing cache was real but not sufficient for gameplay.
- Corrected explicit HTTP protocol default: WinHTTP default0 is HTTP1.1/prior, not curl autoHTTP2.
  ENABLE_HTTP_PROTOCOL133 and HTTP_PROTOCOL_USED134 (73 is max-connections). Supports masks0/1 with
  inheritance/override/validation; HTTP3 unsupported truthfully. WebSocket forcesHTTP1.1. Actual negotiated
  protocol query supported with scalar diagnostics. Loopback verifiesHTTP1.1, notHTTP2 negotiation.
  Final live run190s still three Forza401/self shutdown; every curl protocol value2 means HTTP1.1 (NOTHTTP2).
  Log `/mnt/hdd2/beer-trace/fh6-http11-default.log`. Fix does not establish previous negotiated protocol.
- Final loader build, transport/WebSocket focused tests and scoped diff check pass. All launches retained
  official Beer Steam settings/current Manager prefix. No gameplay/full-suite claim, credential or licence
  modifications. Remaining cause still unresolved; avoid equating native return provenance with independence
  from Beer or Steam unowned-ticket failure with proven Forza shutdown causation.

## FH6 native token-result boundary and UTC repair (2026-12-06) — still OPEN

- Actual Microsoft PE disassembly verified users-provider external IID
  `01acd177-91f9-4763-a38e-ccbb55ce32e0` and internal alias
  `5131d685-4394-4ee6-8c18-bfb5d4aef1ff` return the same root+8 interface.
  Vtable RVA 0x31b780, slots23/24/25 method RVAs 0xefc40/0xf0020/0xeffd0;
  these are member calls with an extra this argument. Diagnostic retains exact native layout gates.
- Added scalar-only Async/ResultSize/Result diagnostics. Corrected external-IID coverage and optional
  bufferUsed handling: FH6 supplies NULL; metadata validation then uses supplied capacity, explicitly
  logs bufferUsed unavailable, and never follows credential pointers. Focused actual-source GDK ABI
  tests pass O0/O2 in results-only and legacy modes, including both aliases, NULL output, bad ranges,
  inaccessible pointers, and privacy. Initial internal-IID-only run observed no target operations.
- External-IID run lasted157s; successful calls initially could not decode because of NULL bufferUsed.
  Optional-output-corrected run lasted214s: headerCount12/bodySize592 calls return S_OK throughout,
  valid tokenSize2539/signatureSize0 with null signature. Other calls return token2368/signature105.
  Four Forza401 responses followed. Empty signatures therefore exist already at the native result
  boundary, not from WinHTTP dropping a returned signature. This does NOT establish native policy
  independent of Beer inputs, or prove the signature absence causes shutdown; null is publicly valid.
  Logs: `/mnt/hdd2/beer-trace/fh6-token-alias.log`, `fh6-token-optional.log` in that directory.
- Independent audit found GetSystemTime incorrectly delegated GetLocalTime. Repaired UTC/local helpers
  with CLOCK_REALTIME, reentrant calendar conversion and milliseconds. Actual included-loader tests
  verify UTC/nonUTC half-hour/DST/rollover, canaries, NULL and Win64 XMM preservation; old implementation
  fails negative control. `make test-system-time test-gdk-proxy-abi`, loader build and scoped diff check pass.
- Clock-corrected first run self-exited181s before Forza requests (not evidence of auth improvement).
  Repeat self-exited172s, four Forza401s, signatures105 on other calls and0 on five calls. Thus clock
  repair is real generic correctness but does not resolve this loading exit. Logs:
  `/mnt/hdd2/beer-trace/fh6-utc.log` and `/mnt/hdd2/beer-trace/fh6-utc-retry.log`.
- All runs kept official Beer Steam session/client-process visibility and Manager current prefix.
  No credential-cache edits, signature fabrication, ownership overrides or game/DLL patches. No gameplay
  or full-suite pass claimed. Remaining generic audit candidates (NOT proven FH6 causes) include HTTP
  SYSTEMTIME header conversion, codec/redirect policy, drained request reuse and CredWrite error semantics.

## FH6 local signing check (2026-12-06) — no observed BCrypt signing failure

- Added opt-in `BEER_BCRYPT_SIGN_TRACE=1` around BCryptSignHash: input/output sizes, flags, padding/output
  presence, returned status and produced length only. No keys, hashes, signatures or input strings logged;
  untouched result pointers are never read on early errors. Crypto semantics unchanged.
  `make test-bcrypt-sign-trace` passed O0/O2/ASan+UBSan/no-SSE cached-environment fixtures, including guard-page
  error paths and exact log privacy assertions; final loader rebuild passed.
- Scoped diagnostic with both requested Steam settings and the current Manager prefix ran 207 seconds and
  ended through the game's own shutdown. Twenty BCryptSignHash calls succeeded (hash32/output64/status0,
  produced64). Other requests had twenty 114-byte Signature lines; Forza had seven empty 10-byte Signature
  lines and seven 401 responses. Log: `/mnt/hdd2/beer-trace/fh6-sign-diagnostic.log`.
- This establishes no observed failure at Beer's signing function, not that Forza's signing operation was
  called or succeeded. Do not correlate these aggregate counts as a proven per-request callchain. The remaining
  distinction is runtime policy/token-result selection vs caller handling before submission.
- Public Microsoft documentation verified `XUserGetTokenAndSignatureData` fields: size_t tokenSize,
  size_t signatureSize, const char* token, const char* signature (32 bytes on Win64, NOT the unrelated 48-byte
  private COM record). Its published result example explicitly handles a null signature. Empty Signature alone
  therefore cannot establish a signing bug. Private users-provider result slot remains unidentified; no guessed
  struct/slot interpretation was added. Reference:
  https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xuser/structs/xusergettokenandsignaturedata

## FH6 local-only diagnostic continuation (2026-12-06) — Windows not required for further investigation

- Added selective `BEER_GDK_TRACE_IID_FILTER` (exact case-insensitive comma-separated IIDs) so unrelated providers
  remain native. Added independently opt-in `BEER_GDK_TRACE_ASYNC_NAMES=1`: known XAsync Begin calls print only
  allowlisted operation constants (`XUserAddAsync`, `XUserGetTokenAndSignatureAsync`) or `other`, never arbitrary
  identity strings. Results-only mode otherwise does not inspect arguments. O0/O2 actual proxy ABI tests pass,
  including inaccessible-pointer gating, filtering and secret-string exclusion. Loader build passed.
- Local run with only XAsync IID proxied reached the same Forza authentication stage, unlike prior broad traces.
  Both requested Steam switches remained enabled; initialization reports OK. Run self-exited at 215 seconds
  before the 240-second cap. Seven Forza 401s; twenty nonempty 114-byte Signature lines on other requests and
  seven empty 10-byte Signature lines on the game-service requests. No values or token contents were inspected.
  Log: `/mnt/hdd2/beer-trace/fh6-selective-async.log`.
- Observed XAsync GetResult slot 11 succeeds 16 times; status polling includes E_PENDING and one cancellation
  (0x800704c7). Pending/cancellation alone are not a signing failure. Begin names all classify `other`, so the
  whitelist did not identify the token/signature operation. These observations do NOT establish that the
  specific token/signature result succeeded or failed: calls internal to the native runtime may bypass returned
  proxies. Numeric returns from void methods must not be interpreted as HRESULTs.
- Local next step remains a correctly identified users-provider token/signature result boundary, logging only
  HRESULT and token/signature presence/length. Public XAsync slot knowledge is not enough to guess private users
  slots. No guessed slot decoding, synthetic signature, token-cache edits or authentication-success override added.

## FH6 Beer Steam service completion (2026-12-06) — init implemented, loading exit still OPEN

- User clarified the intended contract: **Your Steam session** deliberately uses Beer's Steam service;
  routing game calls to Beer is not itself a defect. Keep official mode and Steam-client-process visibility.
- Implemented `SteamInternal_SteamAPI_Init` and `SteamAPI_InitFlat` through Beer's existing interface factory
  and session initializer. SDK contract verified: interface list is NUL-separated/double-NUL-terminated,
  optional `SteamErrMsg` is 1024 bytes; results are OK=0, FailedGeneric=1, NoSteamClient=2, VersionMismatch=3.
  Missing interfaces and unavailable provider fail explicitly. Existing broad interface-version matching remains
  a limitation; no exact-version completeness claim. Ownership/ticket validation is unchanged.
- Added the actual no-argument `SteamAPI_ReleaseCurrentThreadMemory` export. The facade owns no disposable
  API scratch TLS, so it does not release guest TLS, callback state, sessions or tickets. Both synthetic module
  export builders and the implementation registry expose the new Steam API entries.
- `make test-steam-api-init` passes offline/provider-failure/provider-success actual wrapper/resolver fixtures,
  including second-interface rejection, optional error pointers, output canaries and PE exports. Agent O0 tests
  also passed; main rebuilt and reran optimized tests. Provider I/O is substituted in these focused fixtures.
- Live retest confirms `[REAL]` binding for init/cleanup, `SteamInternal_SteamAPI_Init -> OK`, and zero former
  init/cleanup stub calls. FH6 still gets six Forza HTTP 401s and requests `TerminateProcess(self,0)` from
  `0x14546dffb` at 187 seconds, before the 240-second cap. This closes real missing APIs but not gameplay.
  Log: `/mnt/hdd2/beer-trace/fh6-steam-init-retest.log`.

## FH6 OnlineFix loading check (2026-12-06) — loaded, full functionality unverified

- Checked existing `fh6-http-current-prefix.log`, `fh6-accept-retest.log`, `fh6-gdk-safe-retest.log` directly.
  All three explicitly report `onlinefix64.dll` mapped at `0x7fffec6d0000` and `process attach -> 1`.
  `steam_api64.dll` is also mapped at `0x13b400000`, with `process attach -> 1`. Therefore a claim that
  OnlineFix never loaded in these runs is false. Attach success establishes DLL initialization returned TRUE,
  not that all later hooks/services/function calls work.
- Logs confirm the configured System32 Microsoft `xgameruntime.dll` loads and attaches successfully; the
  game-directory runtime shim is not the selected runtime. No DLL/search-path override was changed.
- With the requested official Steam-session setting, the executable's logged Steam imports resolve to Beer
  (`[REAL] SteamInternal_FindOrCreateUserInterface`, CreateInterface, ContextInit, RunCallbacks, etc.), not logged
  guest export addresses. `SteamInternal_SteamAPI_Init` remains a generic stub; the cleanup export
  `SteamAPI_ReleaseCurrentThreadMemory` also logs as a stub. Their role in the loading exit is unproven.
  `GetModuleHandleA("steamclient64.dll")` returns NULL in all three logs; this alone does not prove an error.
- Source distinction: `dll_name_to_handle_in()` selects Beer's Steam handle for explicit non-guest mode;
  `bind_imports()` can prefer exports of an already mapped guest module if present. Do not generalize that
  every possible call bypasses OnlineFix. Actual logged executable Steam imports use Beer in these runs.
- No routing/configuration change or ownership-ticket workaround was made. Basic loading is confirmed;
  complete OnlineFix behavior is not. The official Steam API surface and its returned ownership failure are
  a configuration difference from application-local Steam API execution, not evidence of OnlineFix attach failure.

## FH6 continuation (2026-12-06, later) — compatibility audit; still not playable

- Continued checking Beer rather than treating the Steam rejection as proof of the shutdown cause.
  Kept `BEER_STEAM_CLIENT_PROCESS=1`, `BEER_STEAM_API_MODE=official`, Xbox services and the Manager's current prefix.
- Fixed documented WinHTTP header contracts: comma/semicolon coalescing merges the first matching field,
  duplicate ADD_IF_NEW fails, explicit zero length does not scan input, malformed fields fail with error 87,
  and additions are transactional with truthful error propagation. Short header-name comparisons are bounded.
  NULL OpenRequest accept-types now suppress curl's automatic wildcard Accept; explicit arrays and later
  replacement are honored. New loopback/query/guard-page/rollback tests and existing WebSocket tests pass.
- These corrections did not establish a gameplay fix. Header-contract retest self-exited at 199 seconds before
  reaching Forza Authenticate; Accept-corrected retest self-exited at 174 seconds with three Forza 401s.
  Logs: `/mnt/hdd2/beer-trace/fh6-header-contract-retest.log`, `/mnt/hdd2/beer-trace/fh6-accept-retest.log`.
  All observed AddRequestHeaders calls used ordinary ADD (0x20000000) and succeeded; coalescing fixes therefore
  are not a demonstrated cause of this title's failure.
- New safe metadata evidence: the Forza request is supplied a `Signature` header line of 10 bytes (empty value),
  unlike other Xbox requests with 114-byte Signature lines. Its Content-Type is explicitly supplied, so curl's
  default form Content-Type does not explain this request. Runtime/game-side provenance of the empty signature
  remains unresolved; do not invent a signature, force success, or attribute this to Steam without a call result.
  Handle addresses are reused: correlate header records by request lifetime, not pointer alone.
- Fixed diagnostic GDK proxy Win64 XMM6-XMM15 preservation using scoped SSE2 compilation. Independent actual-source
  96-slot fixture reproduces all ten clobbers in the no-SIMD negative control and passes O0/O2 for the correction,
  verifying output pointers/results. Added `BEER_GDK_TRACE_RESULTS_ONLY=1` to avoid argument/identity-string logs.
  `make test-gdk-proxy-abi` passes. This fixes trace reliability, not a proven non-traced gameplay defect.
- Result-only GDK diagnostic run exited at 144 seconds before reaching the game service and logged no failed
  proxied-method returns. It is not evidence that the empty-signature path succeeded, nor a useful matched
  comparison with the later server-auth stage. Log: `/mnt/hdd2/beer-trace/fh6-gdk-safe-retest.log`.
- Rejected an erroneous research conclusion that response-header clearing on redirects causes the empty outgoing
  Signature. Final-response header replacement is expected; request and response header buffers are separate.
  No redirect-buffering change was made. Native runtime produces token/signature results; Beer has no direct
  XUserGetTokenAndSignature override. A matched successful Windows trace with signature *presence/length only*
  and API HRESULTs would distinguish a legitimate unsigned request from a Beer-induced missing result.

## FH6 continuation (2026-12-06, 00:52) — Steam settings matched; loading exit still OPEN

- Retested with the Manager's **Show the Steam client process** (`BEER_STEAM_CLIENT_PROCESS=1`) and
  **Your Steam session** (`BEER_STEAM_API_MODE=official`), verified in the live process environment.
  Used the actual Manager prefix `~/.beer/prefixes/default`, not the older
  `~/.local/share/beer/prefixes/default` (both exist). Xbox local services/network/native MSXML remained enabled.
- Fixed an independently reproduced general WinHTTP bug: accepted header lines >=8192 bytes were silently
  omitted when building curl's header list. Headers now use dynamically sized storage; allocation failure stops
  transmission and releases the entire list. Added `BEER_WINHTTP_REQUEST_TRACE=1` (counts/sizes only, no values).
  Loopback regression fails the old transport at the 8192-byte boundary and passes the fix at 8191/8192/8193,
  including exact split binary POST payloads with NUL/high-bit bytes. Transport, WebSocket, O0, ASan+UBSan
  (leak detection disabled), loader build, editor diagnostics and scoped diff checks passed.
- This bug **does not explain this run's FH6 requests**: Authenticate POSTs have 14 supplied headers,
  largest line 2552 bytes, body 592 bytes matching declared length, and still receive HTTP 401.
- New direct evidence with the official Steam session: `[STEAM] auth_ticket for app 2483190 failed: this account
  does not own the app`; `ISteamUser::GetAuthSessionTicket` returns handle 0 / 0 bytes, repeatedly.
  No ticket was fabricated or ownership check overridden. This is a real failure but does not alone establish
  that it caused the Forza server's 401 responses or shutdown.
- Scoped run lasted 186 seconds and ended with the game's `TerminateProcess(self,0)` caller `0x14546dffb`,
  before the 240-second cap (systemd result success). No gameplay success claimed. Log:
  `/mnt/hdd2/beer-trace/fh6-http-current-prefix.log`. Earlier diagnostic used the legacy prefix and was deliberately
  stopped; do not use it as a comparison with the Manager's signed-in session.
- Keep both requested Steam settings for further runs. Further ownership-path testing requires a Steam session
  that legitimately owns app 2483190; do not substitute another app's ticket or change authentication outcomes.

## FH6 startup (2026-11-29) — OPEN, supersedes the older OnlineFix error

- Latest (session 2): hang is in the game's own task scheduler, not BD12/GPU. Main thread (lane 0) waits for the Render Thread (lane 1) startup semaphore; the Render Thread waits in a Sleep(1) loop (rva 0x30a56b0) on a task whose state byte +0x34 is 0 (never started). Scheduler lanes 2, 3, 4, 9 have no registered thread. Disproven: version-resource query, semaphore lost wake/overflow, NVAPI, DeleteTimerQueue stub, tid mismatch. Fixed along the way: ReleaseSemaphore now returns ERROR_TOO_MANY_POSTS (298) on overflow. Diagnostics: BEER_STACKS_RAW_RET, BEER_DUMP_GUEST_PTR/ABS, BEER_SEM_TRACE (see /memories/repo/beer-live-runs.md for the run recipe). Next: find why lanes 2/3/4/9 are never created (core count / affinity / CPU-set API results) and identify the stuck task.

- The current install's process attaches and both executable TLS callbacks complete. FH6 creates a real D3D12 device on Vulkan and connects to XWayland. It still exits before creating a game swapchain or presenting a frame.
- The original write AV was a syscall-dispatch bug: after the first `SIGILL`, host signal logging opened the selector and the guest's `NtProtectVirtualMemory` ran as Linux `chdir`. Re-arming interception on signal return restored the real protection request. Capturing the floating-point state in the exception context then fixed an invalid MXCSR restore on `NtContinue`. No game bytes or requested page protections were overridden. Logs: `/tmp/beer-fh6-strace.IBFRMD.log`, `/tmp/beer-fh6-gate-retest.D7hi95.log`.
- Implemented real file basic metadata, CPU-set information, `CreateFile2`, executable ordinal imports (including `d3d12.dll` ordinal 101), ARP-cache lookup, volume enumeration, `GetComputerNameExW`, `GetProductInfo`, registry-backed `GetCurrentHwProfileW`, and `NtQueryPerformanceCounter`. With no guest hardware profile configured, its API reports the missing registry data rather than inventing a GUID. The native counter succeeds live but does not fix the latest crash.
- The null SIMD store at `0x145322d68` disappeared after implementing `MEM_WRITE_WATCH` with Linux asynchronous userfaultfd write protection and pagemap scanning. FH6's previously rejected allocation and its subsequent `NtResetWriteWatch` now succeed. Log: `/tmp/beer-fh6-watch-seh.iojYbs.log`.
- `EnumDisplayMonitors` now runs callbacks on the guest stack, so callback exceptions reach the guest dispatcher. Typed object directories, shared native/Win32 named mutexes, anonymous native semaphores, native single-object waits, `ImageNtHeader`, and `RtlGetCurrentDirectory_U` moved startup past the subsequent native API failures. Named mutexes remain process-local.
- A high-CPU startup loop repeatedly got `STATUS_INVALID_INFO_CLASS` from `NtQuerySystemInformation(SystemProcessInformation)`. Class 5 now builds linked Win64 records from Beer's guest process registry and reports the current process's live guest thread IDs. Cross-process thread details and untracked accounting fields are not available. The live trace shows successful queries and no repeat of the spin. Anonymous `NtCreateEvent` with `OBJ_EXCLUSIVE` now succeeds too: there is no name to reserve. Log: `/tmp/beer-fh6-post-events.can9F9.log`.
- FH6 now exits with a null guest instruction/stack pointer before swapchain creation. `NtOpenThread` and `NtCreateThreadEx` with flags `0x44` still fail in the trace; their relationship to the null context has not been established. No game-specific code, binary patches, or forced-success paths were added.
- **2026-11-29 (later): the game now creates its window and gets into asset loading.** Fixed, in order:
  1. `NtCreateThreadEx` rejected flags `0x44` (HIDE_FROM_DEBUGGER|BYPASS_PROCESS_FREEZE) and the PS_ATTRIBUTE_CLIENT_ID list → protector threads never started → null RIP/RSP. Now accepts flags 1/2/4/0x40 (SKIP_THREAD_ATTACH honoured via `WinThread.skip_thread_attach`), stack sizes, and fills CLIENT_ID; other flags/attributes still fail explicitly. `NtOpenThread` (CLIENT_ID → OpenThread handle) added.
  2. PEB-walk resolver (FNV-1a hash `0x5baf20486d6dc273`) wanted `user32!GetShellWindow`; missing → tail-jump to 0. Added; returns NULL (no shell process).
  3. Hooked-KiUserExceptionDispatcher delivery refused faults on the host-call stack (guest callbacks run there), so the protector's decrypt-on-SIGILL never ran for a callback during `sl.interposer.dll` load. Now delivered on that stack too.
  4. Raw `NtWaitForMultipleObjects` was unimplemented (watchdog spin). Added over `WaitForMultipleObjectsEx`.
  5. `NtQueryVirtualMemory(MemoryMappedFilenameInformation)` failed for built-in modules (ntdll at 0xfef50000...) that the protector finds in PEB->Ldr; now falls back to the loader entry's FullDllName.
  6. xgameruntime.dll (OnlineFix shim; real one is `xgameruntime.rne`) calls `SHGetKnownFolderPath(FOLDERID_PublicDocuments)` and `wcslen`s the result unchecked → added Public / PublicDocuments (and CSIDL_COMMON_DOCUMENTS), created on demand.
  7. `SteamAPI_Init` failed on missing `STEAMHTMLSURFACE_INTERFACE_VERSION_005` → game `TerminateProcess(self,-1)`. HTML surface now served by the offline object. (Self-TerminateProcess now logs its caller.)
  8. `FindNextFileA` on a handle opened by `FindFirstFileW` wrote WIN32_FIND_DATAW (592 B) into the 320-byte A buffer (wide flag was per handle) → stack smash of a std::list. A/W now chosen per call.
- **2026-11-29 (night): asset-loading corruption FIXED.** Root cause: `InitializeCriticalSection*` left `DebugInfo` NULL. FH6's allocator (`0x1429ae810`) enters a bucket's CRITICAL_SECTION only when `DebugInfo != NULL`, so every allocation ran unlocked and workers were handed the same blocks (vtables/map roots overwritten with path text, archive-index lookups returning NULL). Windows 8+ stores `(PVOID)-1`; Beer now does too (64-bit and wow32). Also fixed on the way: async-read completion read `hEvent` after publishing `Internal` (now captured at submit); re-Initialize of a section at a reused address now resets the backend; ThreadBasicInformation now reports other threads' TEB; raw `NtSuspendThread`/`NtResumeThread` added (missing ones made the protector watchdog jump to 0); `D3D12CreateDevice` now returns any device IID that QueryInterface serves. Ruled out by experiment: async I/O (BEER_SYNC_FILE_IO=1), SRW fast path (BEER_FAST_SYNC=0), VirtualAlloc overlap, bcrypt.
- **2026-12-01: past device creation → swapchain + first Enhanced Barrier; now a silent SIGSEGV kill.**
  Fixed, in order: (1) **event handles were odd** (`0x60000000 + slot`): Windows handles are multiples of 4 and
  `OVERLAPPED.hEvent | 1` is a tag, so async ReadFile completions signalled the neighbouring event → FH6's archive
  streaming waited forever after queue creation (`BEER_SYNC_FILE_IO=1` hid it). Now `0x60000000 + 4*slot`
  (`event_handle_for_id` / `event_index_of_handle`). (2) `Windows.Gaming.Input` Gamepad/RacingWheel/ArcadeStick/
  FlightStick/RawGameController statics (no controllers; empty IVectorView/IIterable/IIterator, pinterface IIDs verified
  against Wine) — C++/WinRT threw on CLASSNOTREG. (3) `CoCreateInstanceEx` (was a generic stub: S_OK, NULL pItf). (4) WIC
  `CreateStream` / IWICStream (memory/file) / `CreateDecoderFromStream` (BMP only; FH6 passes a 1-byte buffer → no codec,
  as Windows). (5) `Windows.Media.SpeechSynthesis.SpeechSynthesizer` statics (IInstalledVoicesStatic: one en-US voice;
  no synthesizer instance). (6) `NetworkListManager` (connectivity from the host default route). (7)
  `CallNtPowerInformation` ProcessorInformation (was S_OK stub). Diagnostics: `BEER_ASYNC_LOG`, `BEER_SIGNAL_DEPTH_LOG`,
  `BEER_FAULT_DUMP_RIP=av` now also logs first SIGSEGVs in on_crash and works without BEER_EXCEPTION_DIAGNOSTICS,
  `BEER_CXX_THROW_TRACE` prints ThrowInfo + image return addresses, WMI NotImpl names the object, CLASSNOTREG logs the IID.
- **2026-12-03 (user screenshot): FH6 renders, but Gaming Services still blocks startup.** The game draws its
  own **Invalid Gaming Services Detected** dialog over the rendered scene. This is farther than the earlier
  pre-swapchain stall. The dialog says the installed version is too old, but the screenshot alone does not
  distinguish an outdated DLL from a failed service handshake. The user confirmed it appears **after pressing
  Start Game**, matching the phase of the previously traced handshake failure. Next: verify the loaded runtime
  path and capture the first failing Gaming Services call and HRESULT for this launch.
  In the saved comparison, `fh6-gdktrace.log` loads the System32 runtime from the configured DLL path and
  repeatedly returns `0x89240100` from `InitializeApiImplEx2`. The separate `fh6-gdktrace-folder.log` loads the
  game-directory DLL and reports no version resource. Neither trace has been tied to the screenshot's launch.
  **Fresh reproduction:** User pressed Start Game and confirmed the dialog. The run loaded the configured System32
  runtime and logged `CreateSwapChain #1`. `InitializeApiImplEx2` first returned `0x8924010b` with third argument `2`,
  then repeatedly returned `0x89240100` with third argument `3`. This run did not load the game-directory runtime.
  Log: `/mnt/hdd2/beer-trace/beer-fh6-gdk-live-194000.log`.
  [Microsoft GDK definitions](https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/errorcodes#game-runtime):
  `0x8924010b` is `E_GAMERUNTIME_GAMECONFIG_BAD_FORMAT` (cannot parse the supplied game config);
  `0x89240100` is `E_GAMERUNTIME_NOT_INITIALIZED`, not a version mismatch (`0x89240102`). The trace shows registry
  queries and named synchronization calls, but not their return values. Compare config input and file-read behavior
  against a working installation before attributing this run to a missing service handshake. Stopped the diagnostic
  instance after capturing the dialog; its SIGTERM was deliberate, not a game crash.
  Follow-up: The on-disk config is well-formed XML (root `Game`, config version 1), which does not establish what
  the runtime parsed. The captured call immediately before the first failure included `WindowsIsStringEmpty(NULL)`
  incorrectly returning false through a stub. Added the documented HSTRING behavior and a regression test; its impact
  on FH6 initialization still needs a fresh run.
  Build passed, and `make test-native-loader NATIVE_LOADER_TEST_ARGS=--winrt-string-contracts` passed. The full suite
  did not pass: it segfaulted outside the focused test, and a debugger rerun stopped earlier in the process-snapshot
  contract (`NtQuerySystemInformation` class 5). No full-suite pass is claimed.
  The rebuilt unattended run reproduced both HRESULTs before any injected input; the HSTRING correction is valid
  independently but does not fix runtime initialization. Log: `/mnt/hdd2/beer-trace/beer-fh6-winrt-222736.log`.
  The scoped run ended at its 110-second cap. Runtime disassembly shows the initial `BAD_FORMAT` HRESULT can wrap
  a different underlying error. A second scoped test confirmed that the unpackaged fallback gets a normalized
  Windows executable path and successfully stats the on-disk `MicrosoftGame.config` despite the case difference.
  The filtered host trace shows no open of that file before the failure. Immediately after discovery, the runtime's
  parser setup looks up resource type 500, ID 100 in its own module before proceeding. Check the PE resource directory
  and capture the guest API result before attributing the failure to the XML or to the service handshake.
  Debugger follow-up: the runtime returned `0x80070057` from its discovery helper before reaching the attribute-call
  or parser checkpoints. The earlier host stat alone does not establish that this runtime located the config.
  Root cause of that discovery failure: unpackaged lookup in the Microsoft runtime reuses the buffer
  capacity passed to `GetCurrentPackagePath` after it returns `APPMODEL_ERROR_NO_PACKAGE`. The reference Windows
  implementation leaves both outputs intact; Beer zeroed the capacity, causing the next path copy to fail.
  Corrected `GetCurrentPackagePath` and `GetCurrentPackagePath2` without changing the no-package result or claiming
  a package identity. Added a focused contract test for output preservation and argument validation.
  Build and focused test passed. FH6 now reaches both config attribute probes and loads its embedded schema resource.
  The next failure is `CoCreateInstance` for MSXML 6 XMLSchemaCache (`88d96a07-f192-11d4-a65f-0040963251e5`),
  returning `REGDB_E_CLASSNOTREG`. The top-level error remains `0x8924010b`, and the swapchain still initializes.
  An opt-in in-process XML activation experiment loaded the genuine Windows DLL, but its class factory depends
  on unimplemented `NdrDllGetClassObject`. The installed Wine MSXML server instead returned the real COM objects,
  then asserted because its forwarded target had been mapped without running process attach. Explicitly initialize
  the pending DLLs before calling the factory and retest. Neither experiment bypasses schema validation.
  Retest with `BEER_NATIVE_MSXML6=1`: the Wine forwarder target now runs process attach; six real MSXML activations
  succeeded, the assertion did not recur, and the game created its swapchain. Initialization still returns the same
  top-level error. Independently, lxml validated the unmodified on-disk XML against resource 500/100 from the same
  Microsoft runtime. This rules out a mismatch with that embedded XSD, not a failure in Wine's MSXML path or a later
  service check. Log: `/mnt/hdd2/beer-trace/beer-fh6-winexml-attach-230841.log`.
  A filtered host trace with the same XML setup saw successful stats but no open/read of the on-disk config before
  initialization failed. Next isolate the first failing MSXML method or local file-load step; do not edit the config.
  **Render recheck after a black-screen report:** The debugger run did not reach swapchain creation. With the same
  loader build and System32 runtime but no debugger, file tracing or GDK tracing, a bounded normal launch rendered
  the Xbox Game Studios intro and then the title scene with **Start Game**, verified by two live screenshots.
  No renderer change or rollback was needed for that run. This does not rule out an intermittent startup stall or
  establish that gameplay works. Log: `/mnt/hdd2/beer-trace/beer-fh6-render-check-230068.log`.
- **2026-12-02 (03:40): Gaming Services warning before the title resolved in one configuration; ~3 min exit still OPEN.** The GDK loader calls
  LoadLibraryExW("xgameruntime.dll", 0, LOAD_LIBRARY_SEARCH_SYSTEM32); Beer ignored the flag and loaded the older
  runtime in the game folder, which rejects the game's init options ("XGameRuntime is outdated..." -> "Invalid Gaming
  Services Detected"). LoadLibraryEx(0x800) now searches only System32 = BEER_DLL_PATH dirs / Beer's own system
  modules / API sets, never the app directory (BEER_LOADLIBRARY_IGNORE_SEARCH_FLAGS=1 restores the old behaviour).
  Recipe: the real runtime from the Windows install in /mnt/hdd2/beer-tools/fh6-system32 ->
  `BEER_DLL_PATH=/mnt/hdd2/beer-tools/fh6-system32:$HOME/.local/share/beer/runtime`; the game then goes straight to
  the title screen. Also added NtNotifyChangeDirectoryFile (on the inotify dirwatch, STATUS_PENDING + event + IOSB).
  Exit: protection worker thread 50 (entry 0x145369f9c, created late by 0x14546c843) runs the kill routine with
  status 0 at 140-215 s. Before the kill it opens/maps `forzahorizon6.exe:4` 184x: an NTFS alternate data stream;
  Beer creates a plain file named "forzahorizon6.exe:4" on the ntfs-3g mount (the real stream is xattr user.4,
  26388 bytes from Windows). Test: putting the real stream bytes in that file did not stop the exit (the protection
  rewrote it); backup in /mnt/hdd2/beer-trace/fh6-ads-backup, original restored. ADS support (file:stream ->
  user.<stream> xattr on ntfs-3g) is still a fidelity gap. Next: find the protection's decision input.
  CORRECTION (user, 03:45): with the real runtime the warning no longer shows before the title, but it still appears
  when Start Game is pressed (Gaming Services is first used then).
  Cause (traced with the new BEER_API_TRACE=1 BEER_API_TRACE_MODULE=xgameruntime.dll): the real runtime is only a
  client of the Gaming Services Windows service. After Start Game its thread loops ~34k times: RegGetValueW(HKLM\
  Software\Microsoft\XboxLive, Sandbox) (absent on the Windows install too), CreateMutexExW/OpenSemaphoreW named
  "Wlro_<pid>..." handshake, which nothing answers under Beer, then the game reports "Invalid Gaming Services".
  Fix needs the service side: either Beer implements the GDK runtime APIs itself (XUser/XGameSave/XStore... behind
  InitializeApiImpl/QueryApiImpl) or emulates the service endpoint. Large; not started.
  2026-12-02 (evening): Proton comparison. The Steam build works on Proton Hotfix (Valve's FH6 changes are graphics /
  black-window, wine commit a4366f6); its game folder ships Microsoft's signed xgameruntime.dll. THIS install's folder
  xgameruntime.dll is unsigned, 869 KB, built 2026-05-12, no version resource (not Microsoft's; the game reads its
  version resource). The game never falls back from the SEARCH_SYSTEM32 load (352k retries without a System32 copy).
  CachyOS wine issue #5: the real runtime also needs GetCurrentPackagePath2, PackageFamilyNameFromFullName,
  PackageNameAndPublisherIdFromFamilyName, RegQueryMultipleValuesW (Beer has none yet). Experiment
  BEER_GDK_LOCAL_SERVICES=1 (HKLM GamingServices ForceUseLocalServices=1) with the real runtime: game stalls in the
  intro video (no sign-in window, no runtime thread active). Control-socket client: /mnt/hdd2/beer-tools/scripts/beerctl.py.
  2026-12-02 (night): Gaming Services emulation approved (opt-in, lazy, no resident service). Added the four
  functions (+ GetCurrentPackageFullName/FamilyName/Path, unpackaged -> APPMODEL_ERROR_NO_PACKAGE) with contract tests;
  local-services mode no longer stalls (title screen), Start Game still -> warning. Named semaphores were broken:
  OpenSemaphoreW created a new semaphore and succeeded for any name (the runtime's Gaming-Services handshake "found" a
  service that does not exist), CreateSemaphoreA/W/ExW ignored names. Now one reference-counted object per name,
  ERROR_ALREADY_EXISTS / ERROR_FILE_NOT_FOUND as on Windows (test: named semaphores). Start Game still -> warning.
  NEXT: trace the game <-> runtime boundary (wrap the API tables QueryApiImpl returns) to see which XUser/XGame*
  call fails and with which HRESULT; then implement that service-side behaviour in-process (opt-in manager option).
  2026-12-03: investigation. Proton: Valve's only FH6 change is the force_below window hack (wine a4366f6); Proton
  issue #10000 shows QR-code Microsoft sign-in succeeding in-game under Proton (Steam build). With BEER_GDK_TRACE the
  real (System32) runtime's InitializeApiImplEx2 returns 0x89240100 (options 3, retried ~130k times) / 0x8924010B
  (options 2); it never reaches QueryApiImpl. Its init: GetCurrentPackagePath, MicrosoftGame.config next to the exe
  (present: MSAAppId 000000004CE146F7, TitleId 7bf69384), validation with MSXML6 XMLSchemaCache60, then
  CoCreateInstance(834366da-2d43-4fe3-8dcd-42ff2274bd0d, CLSCTX 5, IID d8adeeb3-9e06-4568-a634-d5e8dd1843ee) = the
  Gaming Services broker. Fixed: RPCRT4 NdrDllGetClassObject was a generic stub returning S_OK without an object, so
  msxml6's DllGetClassObject (which asks it first) returned no factory; now CLASS_E_CLASSNOTAVAILABLE. Native MSXML6
  (BEER_NATIVE_MSXML6=1 + msxml6.dll/msxml6r.dll in /mnt/hdd2/beer-tools/fh6-system32) now creates the schema cache.
  BEER_GDK_SERVICE_PROBE=1 answers the broker class with a logging object: the runtime QIs d8adeeb3 and calls slot 3
  User's Proton 11.0-3 run of THIS install (~/steam-2483190.log, +loaddll,+ole,+module): Wine searched the game
  folder before System32 and loaded the crack's xgameruntime.dll; steamclient/Secur32/Kerberos/MSV1_0 load, then the
  process exits with nothing on screen. So Proton is not a working reference for this install (Beer gets further).
  (ptr, 0, 0x46, out) first. Next: learn the broker interface (MIDL proxy format strings in gamingservicesproxy.dll
  describe each method's parameters), then follow the calls; stop if any is a licence/entitlement query.
  2026-12-03 (later): **REAL RUNTIME INITIALIZES (InitializeApiImplEx2 -> S_OK), title screen ~500 fps, no timed exit
  in 240 s.** Stand-ins in platform/win32_gdk_trace.inc (all behind BEER_GDK_SERVICE_PROBE=1, created only when the
  runtime asks): telemetry (d8adeeb3), WNF server/client (method 3 = HSTRING name of a service-owned named event),
  GamePlatformXRuntimeService (register/unregister callback), GameCoreInitService (method 3 = runtime announces its
  package full name), GrtsUsersSkuSpecificServer / IUsersXalServer (method 8 = auth-stack query, answered "undocked";
  Connect -> one connection object answering Connection v1-9 + IUsersXalServerConnection; every user/token request
  answers "no signed-in user" - NO user or token is invented), GameInviteService (idle registration),
  GameCorePackageIo (method 3: exe path -> {optional HSTRING, package full name}; answered with the registered title),
  GameCorePackageService V10 (recorder; method 32 = package enumeration, 80-byte record decoded, answered from the
  game's MicrosoftGame.config). Platform fixes (general): CoCreateFreeThreadedMarshaler, RoGetAgileReference,
  RoActivateInstance, CoGetApartmentType (follows CoInitializeEx), Co{In,De}crementMTAUsage (all were output-less
  generic stubs -> crashes), Windows.Networking.Connectivity.NetworkInformation statics (status-changed event; queries
  E_NOTIMPL), midl_proxy.py now reads WinRT-named (__x_) proxy tables. Tests: FTM, agile ref, apartment type.
  Diagnostics: BEER_GDK_SERVICE_RECORD=<clsid>, BEER_GDK_WINRT_RECORD=<class,...> (logging recorders), GDK proxy now one
  per object (was exhausted after 256 QueryApiImpl calls).
  FIXED 2026-12-03: "Invalid Gaming Services Detected" came from the game's statically linked GDK code reading
  HKLM\Software\Microsoft\GamingServices CurrentVersion/AvailableVersion. Real Windows stores the installed
  xgameruntime.dll version there (0xa000065f425b8 = 10.0.26100.9656); Beer seeded the Windows build 10.0.19045.5371,
  which is "older". reg_seed_gaming_services now reports the version of the xgameruntime.dll on BEER_DLL_PATH
  (falls back to the old value without one). Start Game now goes on to FH6's "Sign In Required" dialog
  (fh6-gsver.log): XUserAddAsync (obj7 slot 7/8, AddDefaultUserAllowingUI) -> UsersConnection1 method 6 ->
  0x89245106 NO_DEFAULT_USER. STOPPED HERE ON PURPOSE: going on needs a real Xbox/Microsoft account sign-in
  (XAL sign-in UI + tokens); Beer does not invent users or tokens. Decision for the user.
  PackageService methods 8 ("",3,[out] HSTRING) and 15 (full name, [out] HSTRING, probably install path) still E_NOTIMPL.
  Not provided on purpose: XblAuthManager (legacy docked sign-in), Windows.System.User (not needed so far).
  Env: BEER_GDK_SERVICE_PROBE=1 BEER_NATIVE_MSXML6=1 BEER_DLL_PATH=/mnt/hdd2/beer-tools/fh6-system32:$HOME/.local/share/beer/runtime
  2026-12-04: REAL XBOX SIGN-IN PATH (user chose it). With ForceUseLocalServices (BEER_GDK_LOCAL_SERVICES=1) the
  runtime hosts its own XAL user service in-process; Beer provides what it needs, all opt-in:
  - bcrypt ECDSA P-256/P-384 (GenerateKeyPair/Finalize/Export/Import/SignHash/VerifySignature): XAL's device proof key.
    Missing ECDSA_P256 was the local-mode E_FAIL.
  - HSTRING buffers + string ops (WindowsPreallocateStringBuffer etc.): output-less stubs crashed FHE01 after Start Game.
  - Credential Manager (CredWrite/Read/Enumerate/Delete/Free) persisted in <prefix>/beer/credentials.bin (0600):
    XAL's MSA ticket cache. CoCreateInstance(GlobalOptions).
  - WinHTTP transport through libcurl (dlopen), only with BEER_WINHTTP_NETWORK=1; offline as before otherwise.
    Logs verb/URL/status/size only. tests: make test-winhttp-transport; native_sync_contract_test covers the rest.
  - BEER_XBOX_SIGNIN=1 (platform/win32_xbox_signin.inc): FH6 registers no remote-connect prompt handlers, so Beer
    registers them on the first users provider (vtable slot 43, XUserPlatformRemoteConnectSetEventHandlers) and shows
    the MSA device code: log line "[XBOX] Sign in to Xbox: open <url> and enter the code <code>", notify-send, xdg-open.
  Verified: NSAL, device auth, SISU and the login.live.com device code all 200; code shown (fh6-noprobe.log).
  BEER_GDK_SERVICE_PROBE is not needed in local mode (telemetry class 834366da CLASSNOTREG is tolerated).
  NOT YET VERIFIED: everything after the player enters the code (XSTS, token+signature, XUserAddAsync result).
  Manager: one switch "Xbox services and sign-in" sets BEER_GDK_LOCAL_SERVICES, BEER_XBOX_SIGNIN, BEER_WINHTTP_NETWORK,
  BEER_NATIVE_MSXML6; xgameruntime.dll must be in "Extra runtime DLL folders". The GamingServices version lookup now
  runs only with the GDK options.
  2026-12-04 (later): user signed in with their own account (MSA device code -> token 200 -> SISU authorize -> XSTS
  -> PlayFab LoginWithXbox all 200; the saved sign-in is reused silently on the next launch). Next crash (FHE01) was
  the missing WinHttpWebSocket* API (rta.xboxlive.com, PlayFab SignalR): implemented over libcurl CONNECT_ONLY
  (upgrade via option 114, CompleteUpgrade, Send/Receive incl. fragments, Close/Shutdown/QueryCloseStatus, async
  notifications); tests: make test-winhttp-websocket. Both sockets connect (101).
  Then "LOAD FAILED E:0-17". Correction: provider 37e56907 / iid bf2346b2 is XNetworking (not XGameSave).
  xgameruntime refuses it in local-services mode (0x18014bb84: config+0x708 bit0 -> 0x8924010d), as it does
  b884675d (AnalyticsInfo) and af406016 (Package). User chose: Beer provides the refused service, FH6 path only.
  2026-12-04 (night): FH6 NOW REACHES THE GAME'S OWN SERVER AUTH; STOPPED THERE (licence, see below).
  - platform/win32_xnetworking.inc: Beer's XNetworking (21-slot vtable, async results through the runtime's XAsync
    provider 073b7dcb). Bug found on the way: XAsync-provider slot 22 is XTaskQueueTerminate(queue, wait, ...),
    18 is XTaskQueueSubmitCallback, 19 SubmitDelayedCallback (f510/f530/f560 disassembly). Using 22 terminated
    PlayFab's queue with wait=1 -> PFLocalUserLoginAsync never completed (the "LOADING... PLEASE WAIT" + self-exit).
    The caller is PlayFabCore (RegisterConnectivityHintChanged after LoginWithXbox), not the runtime.
  - BEER_XNET_TRACE=1: caller module+offset and guest stack return addresses for the XNetworking query.
  - BEER_HC_TRACE=1: libHttpClient trace level verbose + client callback -> "[HC]" lines (PlayFab's own diagnostics).
  - E:0-17 was PlayFab GameSave: with ForceUseLocalServices PlayFab treats GRTS as unavailable (also needs the key
    HKLM\...\OneSettings\xbox\GamingRuntimeServices\Settings) and picks its in-process Win32 provider, which needs a
    saveFolder; FH6 passes none. The GRTS route is a 17-function private Gaming Services interface (slots 33-49 of
    provider 704c3f58 / iid ab4ae4fb, also refused locally) -- not taken. Instead, under BEER_GDK_LOCAL_SERVICES the
    game's import of PlayFabGameSave!PFGameSaveFilesInitialize goes through beer_pfgs_initialize, which supplies
    C:\Users\Player\AppData\Local\PlayFabGameSaves\<exe> when saveFolder (args+0x10) is empty (hook point:
    beer_guest_import_wrap in the guest-export import branch). Sync then works (ListManifests, CreatePendingManifest
    v:1, download). Note: this created a pending manifest in the account's PlayFab game-save store.
  - Next: POST gameservices.fh6.forzamotorsport.net/Services/o.xtsw (X-Method Authenticate, XBL3.0 Authorization +
    Signature, encrypted body) -> 401, then the game exits (TerminateProcess(self,0) from 0x14546dffb). This copy is
    a Steam build with CODEX steam_emu + OnlineFix (FakeAppId=480, emulated ownership tickets). Getting past it means
    the server accepting a fabricated ownership ticket: stopped per the user's rule. A legitimately owned copy is
    needed to test further.
    User reports the same copy plays on Windows, so the gap may be Beer-side after all. Checked: the game makes no
    Steam ticket call through Beer's ISteamUser (OnlineFix supplies its own), so the Steam part should match Windows.
    Xbox side: all cached tokens (device/title/user/XSTS incl. RP xboxliveauth.forzamotorsport.net) are well formed
    but "ClientAttested": false. xgameruntime has a client-attested title-token request (DeviceToken + TitleId, used
    when it has no RpsTicket; 0x1802a3597), but in local mode XAL gets all tokens from sisu.xboxlive.com/authorize and
    never makes that request (tried: forcing the branch + dropping the cached Ttoken -> SISU refresh, still false).
    Offline (BEER_WINHTTP_NETWORK=0): token refresh fails 0x89235106, no offline mode, same self-exit.
    Open: what Windows' Gaming Services sends differently (attested device? different token path); no reference
    trace available (Proton does not get this far).
  2026-12-06: Windows evidence from the user (docs/fh6-windows-checklist.md; no decrypted auth capture): same
    System32 xgameruntime 10.0.26100.9656 loaded, same TitleId 7bf69384 / MSAAppId 000000004CE146F7, Gaming
    Services 39.118.30001.0; works with Steam running + Xbox app signed in, even with the Windows clock 5.5 h off.
    With Beer's "use Steam session" option the game shows the Steam name (session for app 2483190) but Authenticate
    still gets 401 x7 and the same self-exit. Remaining difference: OnlineFix's Steam ticket (FakeAppId 480 on
    Windows) -- the copy's ownership path, not pursued. Retest only with an owned Steam copy.
    Crash-report check: the latest available Manager log, `Forza_Horizon_6-20261206-002517.log`, shows swapchain
    creation, seven HTTP 401 responses from the game service, then `NtTerminateProcess(self, 0)` on thread 50.
    This run ended with a game-requested exit; the log does not show a segmentation fault or Vulkan device loss.
    User clarified: the close occurred during loading after rendering, not while driving. This is consistent with
    the latest log. The final shutdown caller is `0x14546dffb`; the termination callchain also includes the existing
    worker/shutdown path. The 401 responses precede the exit but do not prove they triggered it or identify which
    authentication input was rejected. No renderer rollback or forced-success authentication change is justified.
- **2026-12-02 (02:50): FH6 TITLE SCREEN.** Nothing was visible because Beer gave the native surface to FH6's second
  top-level window (a disabled WS_EX_TOOLWINDOW popup) while the swap chain presents to the main window; tool windows
  are now surfaceless while a native window exists. The "exit" was the game itself: an "Invalid Gaming Services
  Detected" warning (OK continues). Added GetPackagesByPackageFamily (Gaming Services 39.118.30001.0, Store
  22610.1401.10.0; BEER_GAMING_SERVICES_VERSION) and HKLM\SOFTWARE\Microsoft\GamingServices (CurrentVersion /
  AvailableVersion packed 10.0.19045.5371, LastPackageName). Verified via the control socket: screenshot shows the
  warning, injected Enter -> "Enter Start Game" title screen at ~270 fps. Real keyboard events arrive
  (BEER_INPUT_DIAGNOSTICS). The earlier "hardware-bound licence" conclusion was wrong: the fingerprint reads are real
  but the shutdown followed the warning; re-check whether exit-100 still happens once past it.
- **2026-12-02 (late night): native registry + device/FS controls; exit is a hardware-fingerprint check.**
  Added Nt registry services (platform/win32_native_registry.inc: NtOpenKey(Ex)/NtCreateKey/NtQueryValueKey/
  NtEnumerateValueKey/NtSetValueKey/NtDeleteValueKey/NtFlushKey/NtQueryKey/NtEnumerateKey over the Reg* layer;
  \Registry\Machine -> HKLM, \Registry\User\<sid> -> HKCU; `BEER_NTREG_LOG=1`), NtDeviceIoControlFile /
  NtFsControlFile (log each code once, fail with STATUS_INVALID_DEVICE_REQUEST in the IOSB),
  NtSetInformationProcess(ProcessWorkingSetWatch 15/42). Registry key handles and file handles are now multiples of
  4 (0x71000 + 4*slot, 0x70000000 + 4*slot via fh_handle/fh_index/fh_handle_in_range); CloseHandle/NtClose close
  keys. Contract test: native registry. FH6's protection reads at start-up: SMBIOS (mssmbios\Data), MachineGuid,
  MSLicensing\HardwareID, DigitalProductId, SoftwareProtectionPlatform, TPM, EhStorClass, IOCTL_STORAGE_QUERY_PROPERTY
  (0x2d1400) and FSCTL_QUERY_USN_JOURNAL (0x900f4) on C:. With the calls answering, the same kill routine runs on
  another thread with exit code 0 at ~2:40 instead of 100 at ~3:00: a hardware-bound licence decision. Stopped here.
- **2026-12-02 (night): DLSS-G hang FIXED; exit-100 = protection delayed kill.** The render thread spun in
  sl.dlss_g.dll `while (WaitForSingleObject(swapchain->GetFrameLatencyWaitableObject(), 0) == 0) {}`: DXGI's
  waitable is a semaphore of free latency slots, BD12 returned an always-signaled manual event. Now a semaphore
  (initial = max latency 1, max 16), one count returned per Present (bounded by the max latency; SetMaximumFrameLatency
  raises it; closed with the swapchain) via `bd12_com_set_latency_semaphore`. FH6 renders with DLSS-G loaded (no
  BEER_DLL_DENY needed). Exit 100: protection worker thread (entry 0x145369f9c, mode 3, one of three started at
  boot) sleeps on its own event ~2.5 min, then enumerates/suspends/rewrites every thread and NtTerminateProcess(100);
  the decision is inside the obfuscated protection code with no failing API in its trace. The install is not a Steam
  copy (OnlineFix64.dll + steam_emu.ini); a Proton run outside Steam is killed by the protection after 2.5 s, so no
  comparison yet. Not pursued further: may be the protection reacting to the crack. New: `BEER_SYSCALL_TRACE_THREAD=<wtid>`,
  NtTerminateProcess(self) prints the thread and guest chain.
- **2026-12-02 (later): FIRST FRAMES.** With `BEER_DLL_DENY=sl.dlss_g.dll` FH6 plays the intro Bink video and then
  renders steadily (~500 fps, 3 min) until the exit-100 timer. Fixed on the way: ISteamApps slot 21
  `GetLaunchQueryParam` returned NULL (game strlen("+connect" value) -> AV after the intro; now ""); `xaudio2_9.dll`
  (and _8/_9redist) is no longer faked for LoadLibrary (the export-less stand-in made FH6 cache the module and later
  call the missing XAudio2Create through NULL -> FHE01 after the intro); semaphore slots are reused through a FIFO free
  queue (the single "last closed" hint leaked slots; FH6 exhausted 65536 in ~3 min). Contract tests: wait-all,
  semaphore reuse, suspended-thread affinity.
  OPEN A: with Streamline DLSS-G loaded (`sl.dlss_g.dll`), the game thread waits forever before the first frame
  (event set once by itself via 0x28d23b0 render callback, second wait never satisfied; the DLSS-G worker spins on a
  signaled manual event with 0 ms timeouts). `BEER_REFLEX=0` does not help; `BEER_NO_NVAPI=1` or denying sl.dlss_g
  does. OPEN B: exit 100 from 0x14546dffb (protection code) at ~3:00 after start regardless of progress (also before
  any frame); time-based.
  New diagnostics: `BEER_DLL_DENY=a.dll,b.dll`; `BEER_EVENT_TRACE=<slot,..>`, `BEER_EVENT_TRACE_THREAD=<wtid>`,
  `BEER_EVENT_TRACE_WAITER=<rva>`, `BEER_EVENT_TRACE_CREATOR=<rva>` (create/set/reset/consume call chains);
  `BEER_API_TRACE=1 BEER_API_TRACE_THREAD=<wtid,..>` (every import call of those threads with return rva); the SIGUSR1
  dump (`kill -USR1 <pid>`) reports waited thread handles; `BEER_DUMP_IMAGE=<file>` + SIGUSR1 dumps the decrypted
  image (some functions stay encrypted in memory). dbg_dump_guest_callchain no longer faults at stack ends.
- **2026-12-02: remaining SUD holes closed; PlayFab start-up stall fixed.** FH6 was again killed ~12 s in ("bad frame in
  rt_sigreturn" at the fake-ntdll NtClose stub). Three causes: (1) `hooked_ntdll()` only recognised the old
  `mov rax,imm64; jmp rax` thunks as unhooked, so with real 32-byte syscall stubs every Nt export looked hooked and
  every CreateFileA/GetFileAttributesA went through the guest stub via `call_guest_nested` with the selector at 0;
  the SYSCALL ran as Linux 0x55 creat / 0x3d wait4 / 0xF rt_sigreturn. It now compares against
  `beer_win32_syscall_write_stub` output. This was also why the seccomp backstop broke RE8 (the backstop served those
  calls properly, so the virtual-file path took real files): with the fix RE8 runs with BEER_GUEST_SECCOMP=1 and the
  backstop logs 0 traps in RE8 and FH6 (`[SYSCALL] seccomp backstop:` lines report any future leak). (2)
  `call_guest_nested` now blocks guest calls for the duration (saves/restores the selector). (3) Host calls served in
  the SIGSYS handler returned through the shared `beer_win32_syscall_resume_rip` slot, clobbering a guest resumption a
  handler had armed; they now return via `beer_win32_syscall_resume_rcx` (jmp *rcx, as SYSCALL leaves RCX). Unit test
  added.
  Start-up stall: main thread waited on thread 17, which (in PlayFabMultiplayerWin.dll) waited forever on its worker
  thread 84, created CREATE_SUSPENDED and never resumed: PlayFab calls SetThreadAffinityMask before ResumeThread and
  bails when it fails; Beer refused affinity for unstarted threads. Now stored and applied at start
  (`pending_affinity`). The SIGUSR1 stack dump (`kill -USR1 <loader pid>`) now prints the state of a waited thread
  handle. NEXT: FH6 still exits 100 at ~2.5 min with no Present; game thread 17 waits forever on auto event971
  (rva 0x2911086 <- 0x290cc39), created just before the swapchain/Streamline events; its producer is unknown.
- **2026-12-01 (later): silent kill FIXED — guest SYSCALLs ran as Linux system calls.** Kernel log showed
  `bad frame in rt_sigreturn` from RIP 0xfef611f4 = fake-ntdll NtClose stub: Windows service 0xF executed natively as
  Linux rt_sigreturn. Guest code ran with the SUD selector off because (a) the SIGSYS handler's host-code branch
  re-ran host calls natively and left the selector off, and above all (b) handlers that block guest calls just before
  returning (beer_prepare_direct_guest_resume) trap on their own rt_sigreturn, which was re-run natively — every guest
  exception return resumed the guest unprotected. Fixes (platform/win32_syscall.c): host calls trapped while blocked
  are performed inside the handler (raw syscall; rt_sigprocmask applied to uc_sigmask and never blocking SIGSYS) and
  resumed through the resume stub; a trapped rt_sigreturn routes the frame it restores (at RSP) through the resume
  stub when it returns to guest code; plus a seccomp filter (SECCOMP_RET_TRAP for x86-64 syscalls from IPs below
  4 GiB or in 0x1_0000_0000..0x1_7fff_ffff; BEER_GUEST_SECCOMP=0 to disable) so a guest SYSCALL is never executed by
  Linux. Diagnostics: `BEER_SYSCALL_HOST_STATS`, `[SIGSYS-ENTRY]`, FATAL report if the handler is entered without a
  kernel context. Result: no more kills; FH6 runs ~3 min in the Splash scene (PLM STARTUP), ~2800 PSOs, no Present at
  all, all GPU fence waits matched, then the protector exits with NtTerminateProcess(self, 100) from 0x14546dffb.
  Busy CPU meanwhile: sl.dlss_g.dll worker polls a signaled event; job-system semaphore released ~240k/s.
  NEXT: why no first frame / what the exit-100 watchdog waits for.
- **Earlier OPEN (fixed above): silent kill ~12 s after the swapchain** (systemd: dumped SEGV, no Beer [CRASH]/[FAULT] line ⇒ the kernel could
  not deliver the signal). Under strace: first SIGSEGV at `beer_win32_syscall_signal+0x27` reading `ucontext` with
  rdx = 0xd/0x11 (the SIGSYS handler entered at its first instruction with non-kernel registers, i.e. a resumed context
  whose RIP is the handler entry), then FH6's crash code faults at 0x142003839 ([rdi+8], rdi=0) and recurses. Ruled out:
  guest debug registers (protector only clears Dr0-7), thread suspension (`BEER_THREAD_SUSPEND=0` same), async I/O,
  the WinRT/COM/WIC/power fixes above. Next: find who resumes a context with RIP = handler entry (NtContinue /
  beer_restore_context paths, contexts captured while a thread is entering the SIGSYS handler).
- **2026-11-30: Enhanced Barriers implemented in BD12** (untested in rendering: FH6 never calls Barrier yet).
  `ID3D12GraphicsCommandList7::Barrier` (vtable slot 80, IID dd171223-…, always exposed): GLOBAL/BUFFER barriers =
  one merged memory dependency from the access masks; TEXTURE = that plus a legacy transition between the states the
  two layouts stand for (per subresource range; whole image when the range covers it). Access/layout -> legacy state
  helpers in bd12.h (`bd12_state_for_barrier_access/_layout`), so bd12_state_sync / bd12_layout_for_state apply.
  SyncBefore NONE / NO_ACCESS: no source scope; SyncAfter NONE / NO_ACCESS: no barrier. `ID3D12Device10`
  (slots 76-78: CreateCommittedResource3 / CreatePlacedResource2 / CreateReservedResource2 → Device8 calls with the
  initial layout as a state; castable formats need nothing, textures are MUTABLE_FORMAT). OPTIONS12 now reports
  EnhancedBarriersSupported=1 (no relaxed format casting). `D3D12CreateDevice` returns any IID dev_query serves.
  Result: no FH205, Device10 + List7 + 3 queues created, then the game idles (no heaps/PSOs/swapchain; all threads in
  Win32 waits, ~16 in ReadDirectoryChangesW, main thread is a message pump) — next investigation, not BD12.
- **2026-11-30: fake-ntdll layout regression fixed.** Today's FastPebLock change put ntdll's RW data page on the "spare"
  last page; FH6's protector hooks KiUserExceptionDispatcher with a 2-page NtProtectVirtualMemory (RWX→RX) from the
  private page, leaving the loader lock RX → EnterCriticalSection faulted in TLS callbacks every run. Data page moved to
  FAKE_PE_SIZE-0x3000 (ntdll stubs stop below it). Also raw NtTerminateProcess (self / child handles) added.
- **Earlier OPEN (superseded): Enhanced Barriers.** FH6 now reaches D3D12/NVAPI/MF init and then shows "Your graphics card is not supported (FH205)" because BD12 answers OPTIONS12.EnhancedBarriersSupported = 0. With `BEER_FAKE_FEATURES=41,45 BEER_FAKE_OPTIONS12=1 BEER_FAKE_OPTIONS16=1` (new diagnostic switches) the check passes, the game goes borderless 2560x1440 and calls `D3D12CreateDevice(12_1, ID3D12Device10 {517f8718-aa66-49f9-b02b-a7ab89c06031})` → E_NOINTERFACE → crash dialog FHE01. Needs ID3D12Device10 (CreateCommittedResource3 / CreatePlacedResource2 / CreateReservedResource2 with initial layouts) and ID3D12GraphicsCommandList7::Barrier in BD12. Unidentified NVAPI ids seen: 0xC7026A87 GPU_GetAllOutputs, 0xBC371EE0 DRS_GetNumProfiles, 0xDCB616C3 GPU_GetOverclockStatus, 0xC0599498 OGL_ExpertModeSet (none decide support).
- `make test-d3d12v` does not link (bd12_gpuprof_mark / bd12_live_has missing from its source list) — pre-existing Makefile issue.
- **Earlier OPEN (superseded):** after `media\UI\*.zip` enumeration, crashes at varying addresses (0x14302c004, 0x14302255f, 0x14301805f lookup of `raceLine.swatchbin` returning NULL, 0x143022630 on several threads with a garbage pointer) → likely another memory corruption in asset-index setup. Also a 0-byte file literally named `\` is (re)created in the game dir each run, not via traced Win32 file APIs (raw NtCreateFile?).
- New diagnostics: `BEER_FAULT_DUMP_RIP=<hex>|av` (+ `BEER_FAULT_DUMP_SPAN=<hex bytes before rip>`) dumps regs/stack/code for faults delivered through a hooked KiUserExceptionDispatcher (code is decrypted only at run time). FH6 is not in the manager library: launch with `systemd-run --user --working-directory=<game dir> -p MemoryMax=11G ... loader "<dir>/forzahorizon6.exe"`; a SIGSEGV kill shows up as systemd-run rc=1.
- Tests: native-sync (incl. new NtCreateThreadEx flags/CLIENT_ID, NtOpenThread, NtWaitForMultipleObjects cases), startup contracts, ki-dispatcher, filesystem-policy pass.
- Focused startup contracts (`make test-native-loader NATIVE_LOADER_TEST_ARGS=--startup-contracts`), native sync, virtual-memory, syscall, and `test-ki-dispatcher` pass. The unfiltered native-loader suite still reproduces its previously observed later segfault.

## SIFU: dark/flickering translucent cards (2026-11-26) — OPEN, likely NVIDIA 595+ driver regression

Symptom (user): translucent smoke/light-shaft cards render as dark boxes (blue smoke visible inside), coloured flicker
spreads from them; random places/times; same on D3D11 and D3D12 (SIFU now launches with `-dx12`, manager entry
updated; UE4.26 has D3D12RHI). Frame capture: steps 544-548, pipelines 3e04d586f9f1a4b4 / a770d9a43f38aeac (forward
-lit translucency, GPUScene stride 36, volumetric lightmap, fog volume) stamp near-black into the HDR scene colour.
Ruled out (each tested): blend state (additive ONE/ONE, correct); volumetric fog (r.VolumetricFog=0 still flickers;
fog/scattering volumes dumped: no NaN/Inf); constant buffers (no NaN in used ranges); View.OutOfBoundsMask debug path
(cb0[140].x = 0); GPUScene ScatterCopyCS/Memcpy translation (correct); cross-submission memory visibility
(BEER_BD12_LIST_BARRIER=list: still flickers). Lead: NVIDIA forum reports foliage flicker on Linux in The Crew
Motorfest/Enshrouded/RDR2 with drivers 595.x, 610.57.04 (ours) and 615.x via vkd3d-proton, clean on 580.178.04;
Windows fix 596.36 (bug 5950261) reportedly not in Linux. Next: same spot under Proton (if it flickers too -> driver),
or a 580 driver. New diagnostics (env-gated): BEER_BD12_PSO_DUMP=<dir>[,hash] (stage SPIR-V + blend state per
pipeline), BEER_BD12_NAN_SCAN=<hash,...> (root/table CBVs + CPU SRV buffers at draw), BEER_BD12_SRV_DUMP=<dir>,<hash>
(sampled images copied at list end, written on kill -USR1). Logs /mnt/hdd2/beer-trace/sifu-*-20261126.log.

## GoT volumetric-fog edge blocks (2026-11-28) — OPEN, Windows is clean

Light/dark ~10-16 px blocks along silhouettes against distant fog/sky; only with Volumetric Fog below Ultra.
- Composite pass rt0096, pipeline ca26020e9c0e5706: samples the fog volume TRICUBICALLY (B-spline weights, 8 bilinear
  taps of a Texture3D through a descriptor table: index from Beer's table-offsets SSBO, set 0 binding 0).
- Ruled out: depth buffer, wave ops, blend/depth state, the min/max depth pyramid (cs a707a9727c860214, 160x96 /
  80x48 / 40x24 = 16 px tiles: R = max, G = min, correct), sampler translation. The 3D lookup uses set 2 binding 2 =
  static sampler s12 (trilinear, clamp): the translator numbers static samplers in root-signature order, same as
  bd12_heapdb's set-2 layout. All 3D volumes support linear filtering (BEER_BD12_3D_LOG): fog volumes 256x144x64
  R11G11B10 (fmt 122) / RG16F (83), plus 64x32x64, 32x128x32 (RGBA16F 97), 64^3 RGBA8 (9).
- False lead: pipelines only present in the low-fog capture (18959bfcc021fb58, bfb3b37bfd8dd829, 9f7785dde57d1147)
  are material/terrain shaders (no 3D/pyramid reads).
- So the blocks are most likely already in the fog volume (built by compute passes writing heap-indexed SM6.6 UAVs,
  invisible to the frame capture) - or a Linux-driver issue (Proton not tested).
- Next: capture the volume. BEER_BD12_SRV_DUMP=<dir>,ca26020e9c0e5706 (now armed by creating <dir>/arm, written on
  kill -USR1 to the --cmdline child) captured NOTHING: its scan only covers the first 32 entries of unbounded tables;
  it must use the shader's actual heap indices (or dump every live 3D image of 256x144x64 at that draw). Then find the
  compute pass writing it (BEER_BD12_PSO_DUMP works for graphics; compute equivalent needed).
- New diagnostics: BEER_BD12_3D_LOG=1 (3D image size/format/linear-filter support), BEER_BD12_PSO_DUMP also prints the
  root signature's static samplers. Logs: /mnt/hdd2/beer-trace/got-fog*-20261128*, got-frame3-20261128/{cap,ultra}.

## Ghost of Tsushima reaches gameplay: split raw/typed descriptors (2026-11-25)

User confirmed: GoT plays (New Game -> cutscene -> gameplay). Two GPU hangs (Xid 109) were both descriptor-type
mismatches in Beer's single-descriptor-per-slot heap, which vkd3d-proton avoids on NVIDIA with its split raw/typed sets
(VKD3D_BINDLESS_MUTABLE_TYPE_SPLIT_RAW_TYPED: every buffer SRV/UAV writes BOTH a typed and an SSBO descriptor).
- Cloth solver 524c7c2e7e8bd58d (and variants a7c5911970ce3c99, 594642fe825d656a): reads a TYPED float4 buffer SRV
  (header+4, 280 x 16 B) as a raw/structured buffer. Beer's slot held a texel descriptor; read as SSBO -> garbage
  address -> hang. All loop counts/data were valid (new BEER_BD12_SNAP_CS header-slot capture proved it).
- Hit-mask pass 7633df4f89d9e63e (indirect, first gameplay frame): reads a RAW view (record +404, slot 874) as a typed
  Buffer<uint>; Beer's slot held an SSBO descriptor; texelFetch on it -> hang.
- Fix (bd12_heapdb.c, default on; BEER_BD12_SPLIT_RAW=0 = old model): each CBV/SRV/UAV descriptor buffer has a second
  per-slot array (`heap->raw`, same mutable layout/stride, bound as set 4 at `raw_set_offset`) holding an SSBO
  descriptor for every buffer view, typed or not (encode_raw; also writes {offset,size} metadata for typed views). Set 0
  holds the typed view: R32_UINT texel for raw/structured views in split mode. Translator: heap SSBO accesses -> set 4
  (ssbo_heap policy 4, new shader-cache key: first launch of every D3D12 game re-translates).
- Root arguments: descriptor tables and root constants now carry across a same-type root-signature change (as
  vkd3d-proton). Root CBV/SRV/UAV addresses still cleared (RE9 Xid 31) unless BEER_BD12_KEEP_ROOT_ARGS=1. Added while
  chasing a misread dump; not proven needed for GoT, matches vkd3d.
- Diagnostics added: BEER_BD12_IND_ARGS entries now GPU-stamped ("GPU reached" vs stale); kill -USR1 also prints
  BEER_VK_CHECKPOINTS (hangs rarely fail a submit); BEER_BD12_REC_CS=<hash> prints the SM6.6 record's heap slots and
  their descriptor kinds (at first dispatch and at hang time) - the tool that found the 7633 mismatch.
- NOT YET DONE: RE8/RE9/RE4/PRAGMATA re-check on the split model + carry; commit. Open GoT issues: invisible mouse
  cursor; fullscreen window takes the size of the window below it / clipped by dock and top bar (also Sekiro, WWM).
- Logs: /mnt/hdd2/beer-trace/got-*-20261125.log. Launch: GhostOfTsushima.exe with BEER_DLL_BUILTIN=winmm.

## Pratfall (Godot 4.6.1 Mono) startup (updated 2026-11-26)

**Session creation still blocked:** A user-triggered retry (`/tmp/beer-pratfall-session-retry.log`)
confirmed that `SteamMatchMaking009` uses Beer's offline object and that Steam callback polling runs.
No call reached the instrumented offline `CreateLobby` slot after the click; the bundled Steam API
wrapper was verified to dispatch to that slot. The offline backend cannot create lobbies, but a
failed `CreateLobby` call is not the observed cause of this wait. A second user-triggered run
(`/tmp/beer-pratfall-session-flow.log`) reached the Steam matchmaking accessor at startup, but neither
the public `CreateLobby` nor `CreateListenSocketP2P` entry point fired. Read-only inspection of the
managed code shows that the game selects its own offline lobby and connection managers when launched
without `--steam`, as both diagnostic runs were. Steam API initialization alone does not select online
hosting. The “Creating search party” text is set by the post-scene-load host callback, before the call
to the selected lobby manager. The next local investigation is that manager's prefab-loading and UI
completion flow, not the Steam callback queue. The build also has a separate local-mode menu handler;
its availability in the visible UI and its gameplay result have not been verified.

**2026-11-26 (later): Pratfall now starts and runs** (pratfall prefix; 60 s run: window/swapchain 2544x1301, Steam Input,
save files written; killed by the test timeout, not a crash). Gameplay not yet checked by the user. Chain fixed (all
generic, loader.c):
- `steamclient64!Steam_IsKnownInterface` added (was missing: OnlineFix64 forwards its export to the client's and called
  the null pointer = the old "null callback" blocker). True for the families Beer's interface factory serves.
- Offline-object interfaces extended: inventory, HTTP, music (+remote), parental settings, Remote Play, screenshots,
  timeline, video, game server (+stats). steam_api64 checks all of them; one missing one failed SteamAPI_Init.
- .NET NLS globalization (no ICU): `LOCALE_INEUTRAL` (0x71) / `LOCALE_IREADINGLAYOUT` (0x70) in the locale table
  (INEUTRAL failure = CultureNotSupported for en-US -> FailFast via infinite resource recursion);
  new `GetCalendarInfoEx`, `EnumCalendarInfoExEx`, `EnumTimeFormatsEx` (Gregorian, en-US/ja-JP data consistent with
  GetLocaleInfo), `FindNLSStringEx` (same folding rules as CompareStringW).
- `ws2_32!WSAConnect` (= connect; connect data/QoS -> WSAEOPNOTSUPP like the TCP/IP provider).
- **Fullscreen (2026-11-26):** `SetWindowLongPtrA` / `SetWindowLongA` were stubs returning 0 (Godot 4 sets
  WS_POPUP through the A variant), so the window stayed decorated. Now share set_window_long_value. And Godot's
  fullscreen window is 2 px taller than the screen (2560x1442): Mutter refused fullscreen for a window whose
  min == max size hints exceed the monitor. Fullscreen requests now drop a fixed-size window's size hints
  (re-pinned when leaving), and a desktop-covering borderless resize no longer re-pins. Verified with xprop:
  _NET_WM_STATE_FULLSCREEN at 0,0 2560x1440.
- **Overlay stand-in (2026-11-26):** OnlineFix's SteamOverlay64.dll only checks that
  `C:\Program Files (x86)\Steam\GameOverlayRenderer64.dll` loads (no GetProcAddress on it). New policy
  `beer_module_stand_in_when_missing` (win32_filesystem_policy.h, + test): gameoverlayrenderer(64).dll get an empty
  stand-in module when the requested file cannot be loaded (real file always tried first). Pratfall now runs in the
  `default` prefix (verified 3 launches: setup, fullscreen). The `pratfall` prefix link is no longer required.
- **OPEN, intermittent (1 of 7 runs):** CoreCLR "Stack overflow." on two threads at once (0xc0000409 FailFast),
  each with RSP outside its TEB stack range ("RSP outside!", RSP=0x82cbd0c0). Log
  /mnt/hdd2/beer-trace/pratfall-standin-20261126.log. Not investigated yet.
- **Online sessions (2026-11-26, night):** hosting needs `Pratfall.exe --steam` (launch_data.of: OnlineFix's
  Launcher.exe passes `--steam --rendering-driver d3d12`; without --steam the game picks its offline lobby manager and
  "Creating search party" spins forever), Steam mode `official`, and BEER_STEAM_NETWORKING_LIBRARY
  (~/.local/share/beer/native/steam-networking/libGameNetworkingSockets.so; without it CreateListenSocketP2P -> 0 =
  "Invalid Socket" -> internal CLR error). Godot's D3D12 renderer does not work on Beer (shader creation fails), so use
  Vulkan (no --rendering-driver). With all three: lobby created on Steam, session level loads, player spawns.
- Fixed on the way (generic): Launcher.exe (WOW32) - InitializeSListHead, InitializeCriticalSectionEx,
  EnumSystemLocalesW, LCMapStringEx; PEB32 ProcessParameters (CRT exit read Flags through NULL); truncated host pointers
  in w32 GetModuleHandleExW and the unhandled-exception filter's EXCEPTION_POINTERS. kernel32:
  QueryUnbiasedInterruptTime/QueryInterruptTime(+Precise), GetSystemTimes (thread-pool gate thread; the intermittent
  "Stack overflow." crash), InitializeContext(2)/CopyContext, GetThreadIOPendingFlag, RtlNtStatusToDosError,
  FindStringOrdinal, EventWriteTransfer, IdnToAscii/Unicode, GetNLSVersionEx, IsNLSDefinedString, ResolveLocaleName
  (found by diffing CoreLib's P/Invoke names against Beer; remaining gaps: threadpool I/O family, COM monikers, Var*).
  Steam: ISteamUser voice slots 7-12 now real (platform/beer_steam_voice.c: Pulse mic capture, Opus in Steam's voice
  packet format, per-sender decoders; roundtrip test in make test-steam; interop with real Steam clients untested);
  ISteamInput struct returns (17 digital, 21 analog, 29 motion) fill the hidden return buffer (garbage = NaN movement);
  offline-object interfaces now log "<interface> slot <n>" under BEER_STEAM_DIAGNOSTICS.
- **OPEN (next): GC hang in a hosted session.** Beer cannot suspend/inspect/redirect running threads (SuspendThread is a
  no-op after start, GetThreadContext returns no registers, SetThreadContext -> ERROR_NOT_SUPPORTED). CoreCLR's GC
  suspension retries forever (repeated LocateXStateFeature) when a thread is busy in managed code; the game freezes.
  Plan: signal-based suspension like Wine (handler saves ucontext, parks until ResumeThread; Get/SetThreadContext read/
  edit it; a thread inside Beer reports its guest-entry context). Affects all games (Mono/Boehm GC, DRM) - gate on
  Pratfall, RE8/RE9 and a Unity title.
- **GC hang / session crash work (2026-11-26, late):** signal-based SuspendThread for running threads
  (platform/win32_thread_suspend.inc, SIGRTMIN+5; a thread inside Beer parks at the trampoline return and reports its
  guest-entry context; Get/SetThreadContext read/edit the parked context; `BEER_THREAD_SUSPEND=0` restores the old
  no-op; `BEER_SUSPEND_DIAGNOSTICS=1` logs). The "crash when creating a session" was NOT suspension: **RtlCaptureContext
  reached through the dispatch trampoline captured the host stack** (Rip=beer_tramp_outer_ret, Rsp on the host call
  stack). CoreCLR's managed throw unwinds from RtlCaptureContext, so the first caught managed exception resumed the catch
  on the host stack -> null fault in JIT code with rsp inside the trampoline frame -> unhandled 0xc0000005 (HEAD build
  crashed identically). Fixed: impl_RtlCaptureContext now runs beer_context_fix_caller (as RtlUnwind/RaiseException
  already did) and also captures XMM6-15/MxCsr/segments/EFlags (CONTEXT_FULL|SEGMENTS). Pratfall now gets past lobby
  creation, spawns, ~80 suspend/resume pairs, thousands of managed throws caught. The intermittent "Stack overflow /
  RSP outside!" above is probably the same bug (unverified). `BEER_FAULT_STACK_DUMP=1` (with BEER_EXCEPTION_DIAGNOSTICS)
  dumps regs/stack/code at the first fault. Still to regression-test: RE8/RE9, a Unity title.
- **Hosted-session status (2026-11-26, ~03:40):** manager entry now Pratfall.exe + `--steam` + steam_networking_library
  (Launcher.exe failed: no networking library in the entry -> "Failed to start socket server" -> Internal CLR error; it
  also forces `--rendering-driver d3d12`). Mouse look works online now (an earlier report of no vertical look did not
  reproduce). OPEN:
  - **Jump stutter in a hosted session** (offline jumps are smooth; frame time flat). Not Beer networking: with
    BEER_STEAM_DIAGNOSTICS the host only opens CreateListenSocketP2P, no sends/receives and no CreateSocketPair (the host's
    own player is in-process). Suspects: timing the game's server tick / jitter buffers read (Godot clocks,
    SteamNetworkingUtils GetLocalTimestamp), Steam Input in --steam mode, or the game/crack itself (app 480; compare
    with Proton). Next: frame/physics-step timing diagnostic during jumps.
  - **Invite friends does nothing.** The button calls ISteamFriends ActivateGameOverlayInviteDialog (Steam overlay);
    Beer's ISteamFriends is all steam_vfn_false except GetPersonaName/GetFriendPersonaName, and the Steam session
    (beer_steam_session_*) never requests the friends list. DECIDED (user): implement real invites - fetch the friends
    list from the CM session, Beer-side friend picker on ActivateGameOverlayInviteDialog, send a real lobby invite
    (ISteamMatchmaking InviteUserToLobby / ISteamFriends InviteUserToGame), also groundwork for "Join Game" from the
    friends list. (Rejected for now: copying a steam://joinlobby/480/<lobby>/<host> link.)
  - `BEER_STEAM_DIAGNOSTICS` now also prints per-connection traffic every 5 s and CreateSocketPair calls.
- **FIXED (2026-11-26, late): hosted-session jump hang = Steam vtable calls clobbering XMM6-XMM15.** Found with a
  decompile of Pratfall.dll (tools in /mnt/hdd2/beer-tools/tools: dotnet, ilspycmd, ilverify, pratfall-probe = Mono.Cecil
  patcher + BeerProbe.dll per-physics-step logger; original game files backed up in pratfall-probe/original). The
  player body's y/vy stayed identical for 3-11 physics ticks after a jump; only with the microphone picking up sound
  (BEER_STEAM_VOICE=0 cured it; BEER_STEAM_VOICE_GATE=open reproduces it without talking - the key click opened
  Beer's energy gate for ~0.5 s). Steam interface methods are called by the guest directly through per-slot thunks,
  not the dispatch trampoline, so nothing saved the Windows-nonvolatile XMM6-15; Opus encoding inside
  GetAvailableVoice (and libc vector memcpy, PulseAudio, GNS in other slots) wiped them under the game's physics
  code. Now every slot thunk is `nop5; mov $slot,%r10d; jmp beer_steam_slot_call`, which saves/restores XMM6-15 and
  copies 10 stack-argument qwords; 8192 slots. Also wrapped: SteamUser per-version vtables, offline SteamInput,
  ISteamMatchmaking, ISteamNetworkingSockets/Utils (they were raw function pointers before). Scripted check:
  jumptest.sh (control-socket "key" injection) with GATE=open - smooth after, stalled before.
- **FIXED: "Fatal error. SuspendThread failed with error 5"** (Pratfall, random, in game): a thread parked in the
  suspend-signal handler, resumed and suspended again before it ran, kept waiting without answering (the new signal is
  blocked until the handler returns) -> 2 s ack timeout -> -1. SuspendThread now bumps `requests` (+ wakes the resume
  futex) and the parked loop (suspend_park) acknowledges new requests; ack timeout 10 s. 2-min hosted run: 419
  suspensions, no failure.
- **FIXED (2026-11-27): RE4 Remake crash after window creation** - regression from 210e9a4 (a6eeb13 fine): GetProcAddress
  stopped returning zero-return placeholder stubs, so RE4's protection got NULL for Kernel32/KernelBase routines it
  imports statically (Beep, HeapValidate, SignalObjectAndWait, GetDiskFreeSpaceW, ...). Placeholders are returned
  again for names in g_kernel32_export_names when the module is K32/KBASE (Sekiro's case - invented non-Windows
  exports - stays NULL). 120 s clean.
- **FIXED: Stellar Blade launcher "Couldn't start ... CreateProcess() returned c1"** (error 193): the child-launch
  manifest check rejected SB-Win64-Shipping.exe because its resource directory is larger than the section's raw data
  (legal; zero-filled). The size is clamped to the file data. CreateProcess failures now log the reason.
- **OPEN (2026-11-27): Onimusha crashes ~40 s in (after the intro video), RIP 0x14f541fe0 FA=0x70** (null object in RE
  engine code, reached through anti-tamper-obfuscated code that computed a bad target). Regression from 38049a1
  (210e9a4 and a6eeb13 fine; 38049a1, 4cbf9d7 and HEAD crash 100%). NOT suspension (BEER_THREAD_SUSPEND=0 crashes),
  not RtlVirtualUnwind ctxptrs, not saves, not Beer's shader cache, not thunk alignment/size, not stub slot size.
  It is sensitive to the set of functions Beer implements: BEER_NO_IMPL (new diagnostic) of ANY ONE of
  EventSetInformation, EventWriteTransfer, EventUnregister, ResolveLocaleName, MessageBeep avoids it (repeatable,
  even names never called); NO_IMPL of Beep or WinHttpOpen, BEER_PAD_THUNKS, extra dummy exports
  (BEER_FAKE_EXTRA_EXPORT, sorted first or last) do not. Likely the anti-tamper fingerprints kernel32/user32/advapi32
  via thunk ordering or GetProcAddress results; mechanism not found. Fixed on the way: normaliz.dll now exports
  IdnToAscii/IdnToUnicode (_nvngx imports IdnToAscii), EventSetInformation returns success for registered
  handles (was ERROR_NOT_SUPPORTED). Test runner: scratchpad onitest.sh (log-based, 150 s).
- **Accepting invites (2026-11-28):** provider logs on with chat_mode 2 (CMsgClientLogon field 33) and reads incoming
  friend messages (FriendMessagesClient.IncomingMessage#1 notification, EMsg 146 with target_job_name now exposed
  by cm_job_name(); legacy CMsgClientFriendMsgIncoming 5427); a "[lobbyinvite appid lobbyid]" message is broadcast
  as {"event":"lobby_invite",...}. The loader (steam_invites_poll from the callback pumps) posts LobbyInvite_t (503)
  and opens manager/invite_prompt.py; Join posts GameLobbyJoinRequested_t (333), which Pratfall handles
  (SteamNetworkLobbyManager.OnGameLobbyJoinRequested). Not yet: an invite while the game is closed (Pratfall also
  accepts "+connect_lobby <id>" at launch - the manager could offer that). Untested with a real invite.
- **Invite accepted end to end (2026-11-28)**: friend's invite (MMS, correct field order) -> provider -> Join window ->
  joined the lobby. Then "Stack overflow." (0xc0000409) on a CoreCLR worker: VERSION.dll!GetFileVersionInfoSizeExW
  missing -> delay-load exception -> during its dispatch RSP was on the guest stack while the TEB stack bounds still
  described the host call stack ("RSP outside!"), so CoreCLR saw an overflow. Added GetFileVersionInfo(Size)Ex(A|W).
  OPEN: the TEB-bounds mismatch during RaiseException dispatch itself (any other delay-load miss can hit it; suspect
  seh_call_handler_on_guest_stack's "too close to the guest stack limit" branch or VEH run on the host stack).
- Friend invites (2026-11-26): provider keeps the friends list (EMsg 767/766, requests 815), ops `friends` and
  `invite_lobby` (MMS 6621 + FriendMessages.SendMessage "[lobbyinvite appid=.. lobbyid=..][/lobbyinvite]");
  ISteamFriends slot 33 ActivateGameOverlayInviteDialog opens manager/invite_picker.py (GTK) and posts
  GameOverlayActivated (331) open/close; InviteUserToLobby goes through the provider too. CORRECTION 2026-11-28:
  CMsgClientMMSInviteToLobby is app_id = 1, steam_id_lobby = 2, steam_id_user_invited = 3 (checked against
  steam-user's protobufs) - the original order was right and my "fix" broke it; restored. The provider no longer
  sends a "[lobbyinvite]" chat message: Steam strips client-written invite tags and delivers an EMPTY message (seen
  on the receiving side), so invites rely on the MMS server.
- (superseded) Manager entry must use prefix `pratfall` (the `default` prefix lacks the GameOverlayRenderer64.dll link ->
  "Failed to load steam overlay dll"). Tests: test-input, test-native-loader, test-steam pass.

Symptoms and keywords: Pratfall.exe dies with SIGSEGV ~6 s after launch, after `RoInitialize` delay-load failed and
`icu.dll` not found; unhandled .NET exception in `System.Buffers.SharedArrayPool<char>`; "[SEH] frame 0 pc=...: no
runtime function entry"; fault in a virtual-call stub (`mov rax,[rcx]; mov rax,[rax+0x40]; jmp [rax+0x38]`) with rcx = a
precode address. Prefix `pratfall` must contain `drive_c/Program Files (x86)/Steam/GameOverlayRenderer64.dll` (symlink to
the installed one) or the game shows "Failed to load steam overlay dll" and exits.

- **Generic loader bug fixed (loader.c, `beer_end_fault_dispatch_for_target_unwind`):** a catch that CoreCLR resumes
  itself (own register restore, never RtlRestoreContext) left the fault dispatch in progress and SIGSEGV/SIGBUS masked, so
  the NEXT fault on that thread (the next managed NullReferenceException) was not dispatched and killed the process.
  Cleared in RtlUnwindEx just before the target-frame handler runs. Also `RtlRestoreContext`/`NtContinue` now run
  `beer_prepare_direct_guest_resume` (`beer_restore_context_prepare`). RE8 75 s gate after: ~260 fps, no crash, no Xid.
- **WinRT startup fixed:** `RoInitialize` now resolves for the WinRT delay-load and shares per-thread apartment state
  with COM; `RoUninitialize` balances it. A live run passed the former null call. No activation factories were added.
- **Trace compatibility:** exception/context entry points bypass the API return-logging wrapper so their captured
  caller is not the wrapper's host frame. The old traced run failed on the first C++ throw; the new traced run reaches
  managed target unwind but later gets SIGBUS. Use the untraced run as the reference for the final crash.
- **Two missing .NET imports fixed:** the first native throw decoded to `COR_E_ENTRYPOINTNOTFOUND` immediately
  after the `advapi32!EventSetInformation` lookup. Implementing local ETW registration/teardown and returning
  `ERROR_NOT_SUPPORTED` for metadata submission moved startup into assembly resolution. That exposed another
  `EntryPointNotFoundException`, for `SetThreadErrorMode`, now implemented with per-thread state.
- **AnyCPU assemblies now load:** CoreCLR uses the Windows loader for file-backed assemblies, including IL-only
  PE32 files. Beer maps their sections at image RVAs, keeps the mapping read-only, and never invokes an x86 entry
  point. The live run mapped `System.Runtime.dll` and `GodotSharp.dll` and entered Godot's script discovery.
- **CoreCLR reflection crash fixed:** the GC wrote ordinary relocation metadata over an address later read
  through a stale managed reference. CoreCLR requested the saved-register locations from `RtlVirtualUnwind`,
  but Beer returned only the register values, not the writable locations needed to update roots. The new
  ABI regression failed before the fix. Untraced launches now pass script discovery without `0x80131506`.
- **Certificate enumeration loop fixed:** Godot retried the same root certificate on a failed
  `CryptBinaryToStringA` call. Beer now serializes the existing certificate bytes to PEM. It does not
  change trust decisions or add certificates. The next untraced launch reached Godot's project initialization
  and Steam startup with Vulkan. Build and `make test-input` (including native-loader tests) passed.
- **Current blocker:** shortly after `ISteamClient::ConnectToGlobalUser`, the bundled `steam_api64.dll`
  calls a callback in `OnlineFix64.dll`. The callback jumps through a null pointer in that module's
  private data, outside its declared PE import and delay-import tables. The resulting execute access
  violation at address zero precedes Sentry's `TerminateProcess` call (`0xffff7001`, reported by Linux
  as exit status 1). Logs: `/tmp/beer-pratfall-steam-exception.log`,
  `/tmp/beer-pratfall-null-callback.log`, and `/tmp/beer-pratfall-exit-caller.log`.
- Diagnostics used: gdb with `handle SIGSYS/SIGUSR1/SIGUSR2 nostop noprint pass` (loader uses them), `BEER_EXCEPTION_DIAGNOSTICS=1`.

## Earlier Pratfall startup fixes (2026-11-25)

- Executable: `/mnt/56A4064AA4062CD5/Games/Pratfall/Pratfall/Pratfall.exe`, Godot 4.6.1 Mono.
- Original missing overlay repaired in the isolated `pratfall` prefix: linked the genuine installed
  `~/.local/share/Steam/GameOverlayRenderer64.dll` into `drive_c/Program Files (x86)/Steam/`.
  Actual overlay, bundled SteamOverlay64 and winmm process attaches now succeed. Game files unchanged.
- Generic loader bug fixed: GetProcAddress reused diagnostic-only import slots with no emitted thunk
  (observed timeGetDevCaps -> zero-filled code). Only reuse implementation-backed slots now.
  Native-loader regression failed before the fix and passes afterwards; final build and full test-input PASS.
- Fixed false success from optional DWrite and shell COM calls, added WSOCK32 ordinal forwarding, fixed CPU package
  topology for worker discovery and section-backed virtual memory commits, and removed ICU from the fake DLL list.
- Vulkan 1.4 Forward+ initializes on the RTX 4070 Ti SUPER. OpenGL is not a proven blocker. The game still does not
  reach gameplay. Latest build, `make test-native-loader`, and `make test-input` passed.
- Logs: `/tmp/beer-pratfall-overlay.log`, `/tmp/beer-pratfall-fixed.log`, `/tmp/beer-pratfall-d3d12.log`;
  regression logs `/tmp/beer-pratfall-negative-test.log`, `/tmp/beer-pratfall-native-test.log`,
  `/tmp/beer-pratfall-input-tests.log`. Test processes exited. No gameplay or stability claim.
- User: if lack of OpenGL support blocks this game, stop and inform for now.

## Where Winds Meet after the 2026-11-21 game update: start-up fixed (2026-11-21)

- Protector import check (TLS callback) needed `USER32!GetClipboardSequenceNumber` (constant: Beer's clipboard never
  changes) and `ADVAPI32!ProcessTrace`; the rest of the ETW controller/consumer family was added consistently
  (OpenTraceA, Start/Stop/Control/Flush/QueryTraceA/W, EnableTrace[Ex/Ex2] = access denied, QueryAllTraces).
- `GetFinalPathNameByHandleW` (was a stub) now uses the A implementation.
- **C++ exceptions (all games):** the new trpak check throws `boost::filesystem::filesystem_error`; it crashed while
  being caught. Beer ran the STATUS_UNWIND_CONSOLIDATE callback (the C++ runtime's catch-block runner) on the
  *target* frame's stack, overwriting the exception object in the thrower's frame before the catch destroyed it
  (garbage refcount at object+0x48). Like Windows' RtlRestoreContext, `beer_call_consolidate_asm` now runs the
  callback 0x1000 below the deepest live guest frame (RtlUnwindEx caller, or the exception context when the caller
  is on the host-call stack); fallback to the old behaviour when that is not below the target on the same stack.
- `GetFileAttributesA` no longer reads an uninitialised buffer when a path cannot be resolved; failures are logged
  with `BEER_FILE_DIAGNOSTICS`.
- Result: 150 s runs (DX11 entry) with no crash; filesystem_error/logic_error/UnexpectedEof exceptions caught.
  test-native-loader, test-native-sync, test-ki-dispatcher pass. RE8/RE9 gate not yet rerun after the EH change.
- **Crash at the title ~90 s in (Discord SDK /GS failure, 0xC0000409 p0=2 in discord_partner_sdk.dll+0x3a60c0,
  libuv uv__tcp_connect):** caught with a hardware watchpoint (new diagnostic `BEER_STACKTOP_WATCH=<hex offset from the
  thread stack top>` + `BEER_STACKTOP_WATCH_VALUE`; needs `kernel.perf_event_paranoid` <= 2). The writer was Beer's
  `fill_windows_version`: the SDK calls RtlGetVersion with an uninitialised dwOSVersionInfoSize (32765) and Beer zeroed
  min(size, 284) bytes and set wProductType for any size >= 284, overrunning a smaller struct into the caller's cookie.
  Now, like RtlGetVersion, only exactly 284 gets the extended fields; any other size gets the 276-byte struct.
  `BEER_VERSION_DIAGNOSTICS` logs the calls. 240 s run clean afterwards.
- **Loading speed (all games):** `heap_guard_remove` took 38% of CPU while WWM loaded: Beer's heap size table had
  4096 buckets for millions of live blocks. Now 2^21 buckets. WWM loading much faster (user confirmed).
- **DX12 recommended for WWM** (DX11/BD11 renders the terrain white and grass black; not investigated yet). Library
  entry switched to `--commandline-dx12-control=1`; user enabled "Release pipelines after compiling" (RAM ~10 GB of 14).
- **Asynchronous OVERLAPPED file reads (all games):** handles opened with FILE_FLAG_OVERLAPPED on regular files now
  behave like Windows: a read whose data is in the page cache (preadv2 RWF_NOWAIT) completes inline; otherwise
  ReadFile returns ERROR_IO_PENDING and one of 16 I/O workers does the pread on a duplicated descriptor, then stores
  InternalHigh/Internal (NTSTATUS: EOF 0xC0000011, cancelled 0xC0000120), signals hEvent (ReadFile resets it first)
  and always posts the completion-port packet. GetOverlappedResult(Ex) now waits for such reads; CancelIoEx and
  CloseHandle cancel queued ones. Opt-out `BEER_SYNC_FILE_IO=1`. WWM streams from an HDD with ~4 KB scattered reads
  (3.8k/s) across 492 archives; before, each game thread did one blocking read at a time. New test in
  tests/native_loader_contract_test.c (pass). WWM DX12 240 s clean. Not yet checked: RE8/RE9 (archive reads use
  OVERLAPPED) and other games.
- Notes: API tracing (any BEER_API_TRACE) trips WWM's anti-debug (int3 with rcx=0xdeadc0de). UniCrashReporter
  (boot watchdog) exits 1 immediately, harmless so far. Volume open `\\.\Z:` fails with ERROR_FILE_NOT_FOUND.

## Steam Windows-compatibility follow-up — authenticated public-session join verified; browser count fixed (2026-11-21)

- **Browser ping remains unfixed (confirmed separately after joining worked):** user sees9999 in the session
  browser. Networking-only trace `~/.beer/logs/Chained_Together_1_8_6-20261121-194035.log` shows
  CheckPingDataUpToDate, lobby metadata P2PPING present on ten results, then ParsePingLocationString called.
  Parsing returns false; no estimate API call follows. This is a missing relay-ping location parser/measurement
  subsystem, not missing lobby metadata, incorrect player counts, or the connected peer's RTT. The external
  non-SDR runtime also implements these methods as unavailable stubs (csteamnetworkingsockets.h).
  Added method-specific once-only diagnostics and ping-key metadata presence diagnostics; never log credentials
  or replace9999 with fixed/CM-request/connected-peer timings. Correct return ABI is NOT a browser-ping fix.
  Next actual implementation requires compatible ping-location decoding plus real local relay measurements
  and the estimator; blindly enabling the SDR macro does not supply absent implementation sources.

- **Latest interactive validation succeeded:** user confirmed "Joined successfully" on the updated build.
  Log `~/.beer/logs/Chained_Together_1_8_6-20261121-192756.log` shows host 76561198714405628,
  connection 199667368, genuine authentication, IPv6 ICE end-to-end connectivity confirmed and
  state 0 -> 1 -> 2 -> 3 (Connected), callback 1221 delivered. Later application close reason1000
  "Connection Ended", not rendezvous timeout. This verifies a real public-session join, not every
  host/Windows version/NAT topology or a long multiplayer soak. Host OS was not independently confirmed.

- Supersedes the CA/app-ID blocker below. The external GNS runtime now includes Beer's versioned first-party
  bridge: Valve's pinned root, signed intermediate chains, revocations, actual app identity and real Steam-issued
  certificates are verified before installation. No private key leaves GNS. Installed atomically with a backup
  at the existing manager path. Build/design: [docs/steam-networking-auth.md](docs/steam-networking-auth.md).
- Actual Chained Together log `~/.beer/logs/Chained_Together_1_8_6-20261121-171405.log` confirms app 480,
  signed certificate installation and callback 1222 on the guest pump. Renewal/hourly trust refresh are separate
  from signaling. Auth callback config 202 setter/getter/direct/fallback tested against the real loader.
  New authenticated peer connections/listeners now refuse to start without Current authentication rather than
  emitting self-signed requests after certificate failure. Extended-runtime offline refusal fixture PASS.
- Fresh host 76561199644219519 **replied**: ConnectOK, private/public ICE candidates, 13 inbound signals in
  `/tmp/beer-fresh-win-peer.log`. Game state 1 -> 2 -> 4, reason 5008: "Timed out attempting to negotiate
  rendezvous". This passes the old no-reply/authentication boundary but is not a data connection. Local native
  ICE gathers host/reflexive candidates. Later retry of the old peer had no replies; do not assume it stayed live.
- Browser count fixed: lobby-list field 6 and lobby-data field 3 retain Steam's advertised count for nonjoined
  lobbies. Identity enumeration/permissions still require actual membership; browse/refresh/join tests PASS.
  Relay ping APIs now have correct Win64 signatures (including float-return location age) and honest unavailable
  results (-1.0 age / -2 unknown ping), safe empty strings; no invented measurements. Game's ping9999 marker may
  remain. Fixing a displayed count or ping does not establish a working route.
- IPC: retry EINTR and report the actual failing request; include process ID in reply IDs because provider
  replies are broadcast and games formerly reused game1/game2. Foreign-reply negative control PASS.
  Later real certificate issuance timed out; targeted provider restart restored it. Final genuine auth test
  `/tmp/beer-network-reconnected-auth.log` PASS, not the preceding failed attempt.
- Validation: loader/provider, native-loader callback/ping ABI, full test-input, real-library test-steam,
  offline CA/tamper/revocation tests and genuine certificate/app/key/tamper controls PASS. Final regression logs
  `/tmp/beer-network-final-{build,native,input,steam}.log`. Networking-only interactive launch for fresh join:
  `~/.beer/logs/Chained_Together_1_8_6-20261121-192756.log`. No automatic game input or commit.
  **Direct public-session joining is verified; SDR remains unimplemented and relay-dependent hosts remain unsupported.**

## Chained Together public-session join — timeout reproduced; STUN stall fixed, Windows interoperability NOT fixed (2026-11-21)

- Actual failure in `~/.beer/logs/Chained_Together_1_8_6-20261121-152743.log`: ConnectP2P to
  SteamID 76561199780177792, virtual port 27015, state 0 -> 1 -> 5 (5003, "Timed out attempting to connect")
  -> 0. Callback 1221 is delivered; returning to title is Unreal's connection failure handling, not a crash.
  User clarified the host is a random public-session player, probably on Windows; not a known Beer peer.
- Independent opt-in `tests/steam_p2p_live_probe.c` reproduced a **10.17 s ICE initialization stall** with the
  default STUN hostname, under GNS's global lock. Only the close signal went out after the connect deadline.
  Numeric STUN endpoints avoid it. Added `platform/steam_stun_resolver.h`: real DNS preflight once before
  entering GNS, preserves custom/empty lists, emits numeric IPv4/IPv6 endpoints; no hardcoded server IP.
  Final default-hostname probe sends 21 rendezvous/close messages without that lock stall, but gets **0 replies**.
  Provider acceptance proves submission to CM, not delivery to the remote game. Host availability is unknown.
- **Verified authentication groundwork:** new app-authorized provider `networking_certificate` operation requests
  EMsg 5621 with the instance's public Ed25519 key (field 2) and app ID (field 3). Steam returned a real signed
  certificate for app 480. GNS DOES expose GetCertificateRequest/SetCertificate and ships Valve's root CA;
  assertions that there is no certificate API or that Windows interoperability is inherently impossible are false.
- **Remaining runtime blocker:** the installed GNS has no public flat API for importing the current Steam
  intermediate CA chain or setting app ID (its internal default is 0). Test SetCertificate failed: signer
  13151444190962006299 unknown, followed by GNS reading an unpopulated identity in that failure path.
  Automatic installation was removed; certificate acquisition is diagnostic-only (`BEER_STEAM_DIAGNOSTICS`),
  so normal startup gets no extra request wait. No fabricated certificate, trusted-key override, signature bypass,
  or guest code change. Backend explicitly logs missing stock-Steam CA/app-ID/SDR integration.
- Valve's public `ISteamApps/GetSDRConfig/v1/?appid=480` supplies CA chains/revocations and relay configuration.
  Next milestone is a supported runtime integration for verified CA-chain import + app-ID setup, genuine local
  certificate installation/renewal + auth callbacks, then compatible Windows rendezvous/ICE and SDR (relay-only
  hosts need it). Do NOT claim public-session support from the socketpair two-process test.
- Validation: loader/provider built; real-library `make test-steam` PASS, including two-process reliable P2P,
  offline STUN resolver tests and certificate IPC/error/interleaved-event tests; native-loader and full test-input PASS.
  Real final probe `/tmp/beer-ct-p2p-final.log` STILL times out. Provider restarted with the certificate-capable
  binary; existing game PID 8357 retains the old loader until relaunched. No multiplayer success claimed.

## Steam peer-to-peer networking (ISteamNetworkingSockets ConnectP2P) — built, awaiting two-player test (2026-11-21)

- Why joining failed: Beer served only local listeners; ConnectP2P and the rest of ISteamNetworkingSockets012 were
  no-ops, so a joining player could never open a connection to the host. Applies to every official-mode game.
- Design (user: generic, as Windows does it; friend also runs Beer):
  - Signaling goes through Steam as the Steam client sends it: CMsgClientP2PConnectionInfo (EMsg 5434,
    steam_id_dest=1, steam_id_src=2, app_id=3, rendezvous=6; fail info 5435) carrying the library's
    CMsgSteamNetworkingP2PRendezvous. Provider (steam/provider.c): op `p2p_send` (source = signed-in account,
    plain client message, owned apps only); incoming 5434/5435 broadcast as `p2p_event` / `p2p_fail`. Session client
    (platform/beer_steam_session.c): separate P2P queue, `beer_steam_session_p2p_send` / `_next_p2p_event`.
  - Transport: GameNetworkingSockets (BEER_STEAM_NETWORKING_LIBRARY) with custom signaling + ICE; STUN default
    stun.l.google.com:19302 (override BEER_STEAM_STUN_SERVERS). No Valve relays (SDR) or CA certificates: peers use
    self-signed certs, so this interoperates only with other Beer players. No TURN: two strict/symmetric NATs can fail.
  - platform/beer_steam_networking.c: full native adapter + service thread (signaling in, RunCallbacks), status events
    converted to the Win64 SteamNetConnectionStatusChangedCallback_t (m_info @8, 712 bytes).
  - platform/win32_steam_networking.inc: ISteamNetworkingSockets012 slots 0-27 + RunCallbacks 41, and
    ISteamNetworkingUtils004 (AllocateMessage, GetRelayNetworkStatus = CannotTry, timestamp, Set/GetConfigValue 16/17).
    Slots verified from the flat wrappers in the game's steam_api64.dll (Steamv153). Status callbacks go to a game's
    configured callback function (config 201: connection, listen socket or global) or are posted as callback 1221;
    pumped from Steam_BGetCallback / SteamAPI_RunCallbacks / RunCallbacks. Library messages are copied into Win64
    SteamNetworkingMessage_t objects with ms_abi Release/FreeData.
- Tests: tests/steam_p2p_signaling_test.c (library-level), platform/beer_steam_networking_p2p_test.c (adapter, two
  processes, in `make test-steam`; PASS with and without STUN). Steam/loader suites pass.
- NOT yet verified: Steam actually relaying 5434 between two accounts, and a real two-player join. Needs the
  provider restarted with the new beer-steam (my restart was blocked by the permission classifier), and the friend
  running this same uncommitted build (loader + beer-steam). ISteamNetworkingMessages and the legacy ISteamNetworking
  API are still the offline object.

## Chained Together unsteam launcher — injection, Steam process opt-in, game runs on app 480 (2026-11-21)

- Implemented the remote operations the unsteam launcher needs (platform/win32_remote.inc, platform/win32_child.c;
  details in docs/child-startup.md "Remote operations"): VirtualAllocEx/ProtectEx/FreeEx/QueryEx served inside the
  child over its control socket; Read/WriteProcessMemory via process_vm_*; CreateRemoteThread[Ex] resolved by
  export name in the child (raw starts only inside parent-allocated remote memory); second child gate before
  TLS/entry for remote threads queued while suspended; OpenProcess(child pid) handles reach the same child.
- Live run of the 1.8.6 entry (`unsteam_loader64.exe`, official Steam mode): VirtualAllocEx -> 0x10000 in the
  game, WriteProcessMemory of "unsteam64.dll", CreateRemoteThread(LoadLibraryA) resolved in the child (launcher
  0xfeee4140, game 0xfeee42a0, confirming per-process stub layouts), unsteam64.dll loaded before the game's entry.
- **Steam process (opt-in, user decision 2026-11-21: only for games that need it):** unsteam walks a Toolhelp
  snapshot for steam.exe. New per-game manager flag "Show the Steam client process" (`BEER_STEAM_CLIENT_PROCESS=1`)
  adds a steam.exe entry, with the real pid of Beer's Steam service (`beer-steam serve`, via SO_PEERCRED on
  steam.sock), only while that service accepts connections. Enabled for the "Chained Together 1.8.6" library
  entry only (library.json backup: ~/beer-safety/library.json.0047).
- unsteam next needed `ntdll!LdrRegisterDllNotification` / `LdrUnregisterDllNotification`: implemented (loaded
  notifications with LDR_DLL_LOADED_NOTIFICATION_DATA before DllMain on the loading thread; no unload ones,
  because Beer never unmaps DLLs).
- Result (no API trace): the game runs and renders. Unsteam routes it to app 480 on the signed-in Beer session
  ("Steam session for app 480", "matchmaking ready for app 480", ISteamUtils::GetAppID -> 480). Online play with
  another person is NOT verified. The 1.8.6 entry has no Steam local networking library set (the older entry does).
- With `BEER_API_TRACE=1` the game instead fast-fails (0xC0000409, stack cookie) on a worker thread right after
  its thread-naming RaiseException(0x406D1388). This does not happen untraced; it is a tracing artifact to look at
  separately.
- Tests: test-child-startup, test-child-loader, test-native-loader, test-native-sync pass. Logs in the session
  scratchpad (ct.err). Also regenerated platform/win32_module_exports.h (adds CreateRemoteThreadEx, PtVisible,
  UnrealizeObject, LdrRegisterDllNotification, LdrUnregisterDllNotification). manager_launch_test.py: 5 pass.

## Chained Together wrapper startup — real suspension implemented; remote operations pending (2026-11-21)

- Filtered startup trace `/tmp/beer-ct-startup-trace.log` confirms the launcher calls CreateProcessA,
  VirtualAllocEx(process, NULL, 14, MEM_RESERVE|MEM_COMMIT), WriteProcessMemory, CreateRemoteThread,
  then ResumeThread. Remote allocation currently fails; the subsequent write uses address zero. Merely
  changing the Steam app ID or implementing suspension cannot complete this sequence.
- Generic CREATE_SUSPENDED support now uses `platform/win32_child.{c,h}`: private startup socket handshake,
  readiness before guest initialization, real primary-thread handles (namespace 0x39), nested suspend counts,
  release on ResumeThread one-to-zero, primary/process exit separation, wait/close/pre-start termination,
  transactional failure cleanup and child reaping. No Steam routing, ownership or guest binary changes.
- Independent host fixtures O0/O2/ASan+UBSan, actual Win32 wrapper fixtures, native-loader and native-sync tests
  passed; final loader built. Main-agent rerun `make test-child-startup test-child-loader` passes. Fixtures do
  not yet prove a real PE64/PE32 suspended-entry integration or this game's multiplayer startup.
- Remaining milestone: secure per-child RPC for real remote virtual memory and remote guest thread creation,
  with child-side TEB/ABI setup, target-address validation and timeout/crash/lifetime tests. Parent-issued
  synthetic API addresses must not be guessed or blindly executed in the child. See `docs/child-startup.md`
  for deliberate limits. Launcher Spacewar routing and online session creation are NOT fixed by this milestone.

## Alternate Chained Together launcher — startup crash repaired (2026-11-21)

- Follow-up manager failure: new **Chained Together 1.8.6** entry had empty Loader values, and subsequent edits
  removed `SetConsoleTextAttribute` from implementation/dispatch/tests (export names alone remained). Latest
  manager log `Chained_Together_1_8_6-20261121-012754.log` reproduced the original null call. Restored the API,
  dispatch entry and tests, rebuilt, and configured the new entry with the installed networking library too.
  Native-loader and five manager-launch tests pass; no extra loader/game arguments required. Disk space recovered
  to 17 GB free at this check. Reload the manager before launching so stale in-memory settings are not reused.
- `unsteam_loader64.exe` in the second installation called a null dynamically resolved console-color API
  (return address `0x140009e9b`, output handle -11, attributes 14). Added `SetConsoleTextAttribute` with an
  explicit Win64 signature and truthful ERROR_INVALID_HANDLE for Beer's no-console processes; regenerated
  public system-DLL exports. No fabricated console buffer, authentication ticket or guest binary changes.
- Negative-control native-loader test failed on missing export; rebuild and final native-loader ABI tests pass,
  checking kernel32/kernelbase ownership and invalid/no-console handles. Editor diagnostics clean.
- Retest started the real shipping executable, created the 2560x1440 Vulkan swapchain and local P2P listener
  (`GetIdentity -> 1`, port 27015 -> 65536), and continued rendering/resource work during the bounded 100s run.
  Log `/tmp/beer-ct-console-fixed.log`. Launcher exit1 is separate from the child continuing to run.
- This copy requests app 2567870; provider rejects games_played/auth tickets because the account does not own it.
  Multiplayer is not verified. CREATE_SUSPENDED is also still unsupported (child starts immediately).
- Full `make test-input` blocked compiling win32_gdi.c: root filesystem 100% full, ENOSPC writing dependency file.
  No user files deleted to free space. Existing manager entry still points to the earlier working installation.

## Chained Together — manager launch repaired (2026-11-21)

- The 2026-11-17 solo/training fix depended on an explicit `BEER_STEAM_NETWORKING_LIBRARY`; the saved manager
  entry did not include it. Its 2026-11-19 launch therefore still had no local transport.
- Added an opt-in **Steam local networking library** per-game Loader value, with a file picker and `~` expansion
  before passing the path to the loader. Configured Chained Together's existing manager entry to use the persistent
  `~/.local/share/beer/native/steam-networking/libGameNetworkingSockets.so`. Other games remain unchanged;
  inherited/Advanced environment overrides still work when this value is blank.
- Restarted the manager and invoked its normal `Manager.launch` action. Both launcher and shipping child received
  the expanded installed path, without `LD_LIBRARY_PATH`. Log confirms backend initialization, `GetIdentity -> 1`,
  and real `CreateListenSocketP2P port=27015 -> 65536`. User handled all game input; capture shows actual solo
  gameplay at ~59 FPS, not just a title screen. Left the game and manager running.
- Validation: five manager-launch regression tests (including opt-in, expansion, precedence and picker metadata),
  old-table negative control, actual GTK Edit/Save round-trip, `make test-steam`, installed-library real-resource
  tests, Python compile and diff checks pass. No loader/native graphics changes for this fix; no long soak or
  remote multiplayer claim.
- Evidence: `~/.beer/logs/Chained_Together-20261121-002103.log`, gameplay capture
  `~/Pictures/Beer/ChainedTogether-Win64-Shipping-20261121-002151.png`.

## Chained Together — solo gameplay works (2026-11-17, user confirmed)

**RESOLVED:** entering gameplay returned to the title screen; it was not a crash or GPU device loss.
User confirmed "works now" after the real local networking backend was enabled.

- The earlier lobby-only diagnosis below was incomplete: the signed-in Steam session and matchmaking were
  already initialized (the installed proxy selected app 480), but the solo listen-server path called unsupported
  `ISteamNetworkingSockets012` methods. No `CreateLobby` call occurred at the initial failure boundary.
- First blocker: `GetIdentity` (vtable slot 21, caller 0x14377fdf1) returned false through the shared zero stub.
  It now returns the actual provider-session SteamID using the documented 136-byte packed
  `SteamNetworkingIdentity` layout (type 16, payload size 8). Unknown identity still fails and clears output.
- Next blocker, exposed after that fix: `CreateListenSocketP2P` (slot 2, caller 0x143782661) returned invalid
  handle 0, so Unreal failed to initialize its solo listen server and returned to title.
- Added `platform/beer_steam_networking.{c,h}`: an opt-in native GameNetworkingSockets C-API adapter, with
  Win64 wrappers in `platform/win32_steam_matchmaking.inc`, for genuine P2P listeners and poll-group
  creation/assignment/polling/destruction. Handles belong to Valve's real backend; no dummy socket or lobby
  success, guest-code patch, fabricated certificate, or forced game branch was used. Guest callback options
  are rejected rather than invoked with the wrong native ABI. Remote Steam signaling/relay authentication
  remains unavailable: this result validates solo gameplay, not multiplayer interoperability.
- Backend activation: `BEER_STEAM_NETWORKING_LIBRARY` points to `libGameNetworkingSockets.so`.
  Persistent installed copy: `~/.local/share/beer/native/steam-networking/libGameNetworkingSockets.so`, alongside
  `libprotobuf.so.32*` and both licenses. Library rebuilt with `$ORIGIN` RPATH for its adjacent protobuf runtime.
  This is optional/explicitly enabled, not automatically enabled for all manager launches.
  Successful diagnostic run used the temporary build `/tmp/beer-gns-build/bin/libGameNetworkingSockets.so`
  with `LD_LIBRARY_PATH=/tmp/beer-gns-deps/root/usr/lib/x86_64-linux-gnu`, official Steam mode, existing default
  prefix, FMOD audio and the manager's shader-cache/vkd3d-shader settings.
- Diagnostics: `BEER_STEAM_DIAGNOSTICS=1` logs lobby requests/results, callbacks, identity and listener creation;
  unsupported-method callers are deduplicated so per-frame SDK polling cannot hide gameplay-only calls.
  Main evidence: `/tmp/beer-ct-transition2.log`, `/tmp/beer-ct-identity-run.log`,
  `/tmp/beer-ct-transport-run.log`; final desktop capture `/tmp/beer-ct-result.png`.
- Validation: loader builds, `make test-steam`, `make test-input`, identity ASan/UBSan tests, and real-library
  resource tests passed (duplicate virtual port rejected, close/rebind, poll-group lifetime and invalid handles).
  Final gameplay success confirmed interactively by the user; no claim of multiplayer or long-duration soak.

## Future: replace Chained Together's third-party GameNetworkingSockets dependency

- The current opt-in `BEER_STEAM_NETWORKING_LIBRARY` / `libGameNetworkingSockets.so` adapter is an external Valve
  runtime installed under `~/.local/share/beer/native/steam-networking/`. Remove this runtime dependency in a
  future task by implementing the required `ISteamNetworkingSockets012` local-listener and poll-group subset
  directly in Beer and routing the existing Win64 wrappers to that native backend. Keep the Steam identity and
  handle semantics truthful; no success-shaped fake handles or guest-code bypasses.
- Scope the first milestone to solo/training mode (listen-socket lifecycle, virtual ports, poll groups, receive
  ownership and close/rebind tests), then verify the game reaches gameplay with no external networking library.
  Preserve the GameNetworkingSockets adapter temporarily as an optional test/reference backend during migration.
- This does **not** make friend/online multiplayer a free follow-up: compatible Steam peer signaling, authentication,
  direct connections and/or relay support need a separate design and interoperability test with a real second
  player. Do not claim online support from local-listener tests.
- Live-run preference: user handles all inputs as soon as the window opens. Do not automate clicks/keys;
  continue investigating for approximately a minute after launch before checking the attempt.

## Chained Together — sprint (Left Shift) did nothing (2026-11-21)

- Cause (generic, all Unreal games): UE turns WM_KEYDOWN VK_SHIFT/VK_CONTROL/VK_MENU into the side-specific key via
  `MapVirtualKey(scan, MAPVK_VSC_TO_VK_EX)` and binds only LeftShift/RightShift etc. Beer's scan->VK lookup returned
  the first VK with that scan code (generic VK_SHIFT 0x10 for 0x2A), and had no entries at all for 0xA0..0xA5, so
  every Shift/Ctrl/Alt binding (sprint, crouch, ...) was dropped. MAPVK_VSC_TO_VK (type 1) also returned
  side-specific keys for the right-hand ones where Windows returns the generic VK.
- Fix: `scan_code_to_virtual_key(code, distinguish)` — type 1 generic, type 3 VK_LSHIFT/VK_RSHIFT, VK_L/RCONTROL,
  VK_L/RMENU (right Ctrl/Alt by the E0 prefix); VK->scan entries for 0xA0..0xA5. The message-queue key state
  (`beer_win32_apply_input_message`, now with lParam) also sets the left/right VK from the scan code/extended bit,
  as Windows' GetKeyState does. Tests added to directinput_format_test.c; `make test-input` passes.
- `BEER_INPUT_DIAGNOSTICS=1` now also logs `[INPUT] MapVirtualKey(scan 0x2a, VSC_TO_VK_EX) -> 0xa0` once per key.
- Launched via the manager's own `Manager.launch` with the library entry; the user tests sprint in game.

## WORK PLAN (read first, every session) — agreed 2026-11-11

**PENDING after 2026-11-13 session (all work since 14bdfde is UNCOMMITTED).** Done that day: RE8 RT ~parity with
Proton, DLSS, DLSS FG + Reflex (XMM6 fix), RE9 DX12U mesh path (barycentrics). User's major pendings, in order:
1. **Ghost of Tsushima: get into actual gameplay** (title renders as of 14bdfde).
2. **RE8 1.3x RT hang** (title hang only when the game STARTS at ImageQualityRate=1.3 with RT; see "RE8 RT hang
   at 1.3x"; config currently 1.0, backups in /mnt/hdd2/beer-backup/re8-config.ini.*).
   **2026-11-13 user report:** RE8 plays through (past the Donna section) at 1.3x + RT, 120 fps, GPU ~60%, no
   stutter or spikes. Proton by comparison loses the VK device in RT now and then and can't play the RE Engine logo
   videos. Still to check: whether the hang when the game STARTS at 1.3 is still there.
0. **(Next session first, user 2026-11-13) Finish DXR:** local root signatures (shader-record arguments; dxil-spirv
   has `converter_add_local_root_*`) and state objects without a DXIL library (collections / config-only). DXR stays
   default-on meanwhile; Stellar Blade dies at start-up until then (see "DXR / mesh / VRS default-on" below).
0b. ~~Audio distortion in new RE Engine games~~ **FIXED 2026-11-14** (user confirmed clean in RE9, no audible lag).
   Symptom: "radio in bad weather" noise/distortion ON the sound while it plays (RE9, PRAGMATA, Onimusha); silence
   clean. Cause: the Pulse stream asked for a 140 ms target buffer, so PipeWire raised the device quantum to its
   2048-frame max (~43 ms); the WASAPI clock (position = server-heard + BEER_AUDIO_LATENCY_MS 40 ms) counts the
   device's own ~2-period buffer as "queued", so the stream itself held ~0 ms and PipeWire padded every quantum.
   Proof chain: BEER_WASAPI_DUMP (new; raw client packets) sounded clean; `parec --monitor-stream=<Beer sink-input>`
   matched the dump at 58-71 dB (bit-exact path); pw-top ERR 0; paplay of the dump during RE9 clean;
   BEER_AUDIO_LATENCY_MS=150 clean. Fix (generic): target buffer 50 ms (`BEER_AUDIO_TARGET_MS`, 20-400) => quantum
   512, margin 40 ms suffices. Remaining underruns only in the first ~6 s of start-up. Method: dump the client mix,
   record ONLY Beer's stream (`--monitor-stream`; the sink monitor also had a browser stream), A/B by ear.
0c. **WOW32 bring-up with the SIFU FitGirl installer (2026-11-14, user: "make Beer support it bit by bit").**
   `/mnt/hdd1/Downloads/setup.exe` = Inno Setup loader (PE32) -> extracts `setup.tmp` (Delphi VCL wizard, PE32) to
   C:\Windows\Temp\is-*.tmp and runs it with /SL5. Crashed runs leave is-*.tmp dirs there (harmless).
   DONE (platform/wow32_win32.inc, new; platform/wow32.inc):
   - Loader stage runs end to end: extract, hidden STATIC window + subclass, CreateProcessW child, wait, exit code,
     cleanup. Only a crash at its own shutdown remains (eip 0x40681e, after DestroyWindow; likely RaiseException).
   - kernel32: pseudo system modules (GetModuleHandleW, LoadLibrary* for system DLLs), GetSystemInfo (36-byte
     layout), 32-bit critical sections (futex), Interlocked*, TLS in TEB32 slots, Local/Global heap, VirtualAlloc/
     Free/Query below 2 GiB, SECURITY_ATTRIBUTES / PROCESS_INFORMATION / handle-array translation (Wait*/MsgWait*:
     4-byte HANDLE arrays; the 64-bit impl read 8-byte entries and returned at once, so the loader deleted
     setup.tmp while the child started -> child exit 1, no output), FindResource*W, disk free space, FormatMessageW,
     GetFullPathName (32-bit lpFilePart), BSTR/VARIANT basics, ~90 forwarders.
   - **Widening rule** `w32_widen`: sign-extend only 0xFFFF0000+ and HKEY 0x80000000..0xFF; zero-extend the rest
     (Beer's HWND 0xD000xxxx / HDC 0xDC.. were mangled by plain sign-extension).
   - user32: window-procedure bridges both ways (64 bridges; CREATESTRUCT/WINDOWPOS/MINMAXINFO/NCCALCSIZE/
     STYLESTRUCT/WM_SETTEXT copied below 4 GiB), Set/GetWindowLong(GWL_WNDPROC), CallWindowProc, RegisterClass(Ex)W,
     Peek/Get/DispatchMessageW (28-byte MSG). loader.c: predefined control classes (STATIC, BUTTON, EDIT, ...) now
     exist with DefWindowProcW when not registered by the program (was ERROR_CLASS_DOES_NOT_EXIST).
  Previous boundary: setup.tmp (child) stopped at GetDC/GetDeviceCaps -> NULL call. It imports 377 more functions: user32 153,
   gdi32 82, comctl32 35, kernel32 43, oleaut32 15, ole32 13, advapi32 12, shell32 8, mpr 5, winspool 5, version 3,
   comdlg32 2, msimg32 1. Also needed: CreateThread/ExitThread (WOW32 threads), SEH (RaiseException/RtlUnwind,
   FS:[0] chain; Delphi raises in normal flow), 32-bit DLL images (FitGirl's ISDone/unarc). Beer draws no standard
   controls, so the wizard UI would be invisible: try Inno's `/VERYSILENT /SUPPRESSMSGBOXES /DIR=...` path first.
   FOLLOW-UP 2026-11-19 (user paused TLauncher to work on this installer):
   - Reproduced against `/mnt/hdd1/Downloads/setup.exe` in isolated prefix
     `~/.local/share/beer/prefixes/installer-test`. All launches used transient services with ExitType=cgroup,
     RuntimeMaxSec=65, MemoryMax=6G, MemorySwapMax=0 and BEER_PHYS_MB=6144; no automatic installer clicks or install.
   - Important general ABI finding: an unknown import currently receives a zero-returning thunk with arg_bytes=0.
     For stdcall APIs with arguments this leaves the guest stack unbalanced. The resulting later EIP=0/stack-data
     jumps were NOT all independent missing function pointers. Do not guess missing signatures or claim the
     unsupported-import policy itself is fixed; this session adds known signatures only.
   - Added PE32 forwarding for existing GetDC/GetWindowDC/ReleaseDC/GetDeviceCaps, CreatePalette/GetStockObject,
     CreateFontIndirectW, LoadIconW/LoadCursorW, MulDiv, SystemParametersInfoW, GetKeyboardLayout, SetWindowTextW,
     plus existing OLE initialization and class/menu compatibility handlers with correct stdcall argument bytes.
     Some existing shared handlers (OLE/menu/class icon behavior) remain limited/stubs; exposing them is not a
     claim of full COM/menu support. No title-specific branches, guest EXE edits, or failure bypasses.
   - Added custom PE32 GetObjectW marshaling: LOGFONTW92/LOGPEN16 fixed layouts, LOGBRUSH12, BITMAP24/DIBSECTION84.
     Refuses to truncate bitmap data pointers above 4 GiB. Added WNDCLASSW40 output marshaling with guest/native
     WndProc identity conversion; CharLowerW character/string semantics; GetKeyboardLayoutList uses 4-byte HKL
     output slots (native output slots are 8 bytes). ImmIsIME returns false coherently with the single ordinary
     installed keyboard layout; this resolved an actual unguarded dynamic lookup/call in Delphi initialization.
   - BEER_W32_TRACE now names unresolved GetProcAddress requests. Debugger read-only child-following runs showed
     the later balanced-stack null call returned to 0x53aecc (ImmIsIME wrapper). Diagnostic files:
     `/tmp/beer-setup-baseline.log`, `/tmp/beer-setup-gdi.log`, `/tmp/beer-setup-keyboard.log`,
     `/tmp/beer-setup-gdb2.log`; `/tmp/beer-setup-child.core` is an investigation dump, not a guest patch.
   - Latest run `/tmp/beer-setup-title.log`: child passes VCL initialization, creates hidden application windows,
     sets title, opens source installer, seeks to overlay offset0x5a0027 and reads/decompresses metadata (including
     64 MiB VirtualAlloc). Then faults at child EIP0x425042 reading0x8 (EAX/EBX0). Root cause NOT established:
     examine original fault and surrounding Delphi exception state before blaming decompression or payload.
     Parent shutdown fault at0x40681e remains (was reproduced, not resolved). No visible wizard/install success.
   - Regression coverage in tests/native_loader_contract_test.c: exact API argument byte counts, DC/DPI and signed
     MulDiv forwarding, LOGFONT/brush/bitmap/class-info and keyboard-list canaries, short bitmap rejection,
     procedure identity round-trip and CharLowerW. make test-native-loader and full make test-input passed;
     final test rerun below/terminal log `/tmp/beer-setup-final-contract.log`. Changes are WoW32-scoped; no new
     RE8/RE9 live gates performed for this increment. Concurrent unrelated graphics/NGX edits were left untouched.
   FOLLOW-UP, same date ("continue a bit more"):
   - Identified why the metadata lists were null: Delphi's own unit runner had completed only33 of153 units.
     GlobalAddAtomW and RegisterWindowMessageW had actually executed with unknown-import arg_bytes0 and damaged
     its stack. Correct4-byte forwarders to existing implementations move initialization to unit51. This was
     NOT evidence that the loader should run CRT constructors itself: the executable already runs its own units.
   - Next real fault0x4090ce reads static TLS through FS:[0x2c], which was null. Implemented PE32 executable TLS:
     relocated directory VAs, DWORD vector/index0 (separate from dynamic TlsAlloc slots), copied template,
     zero-filled tail, PE alignment, bounded template/index checks, per-thread setup, and process-attach TLS
     callbacks before entry. PE32 DLL loading/thread creation remain unsupported; this is not full WoW64 TLS.
   - Added observed RegisterClipboardFormatW4 forwarding and CoInitialize4 forwarding to existing compatibility
     handler (not full COM). Native-loader tests now cover TLS template contents,64-byte alignment, zero-fill,
     distinct thread blocks, malformed ranges/index/alignment/oversize and no-directory behavior.
   - Verified new live core: unit counter0x553af8=0x99 (153), list globals0x556eac populated. Old metadata fault
     0x425042 is passed. Parent also now exits via ExitProcess(139), propagating the failed child result, instead
     of the old cleanup0x40681e fault; consistent with TLS being required there too, not a shutdown bypass.
   - Current first observed failing call: missing SendNotifyMessageW(hwnd0xd0000001,msg0x496,wparam0x2711,0),
     leaves16 argument bytes on stack and child jumps into stack0x1010ff78. Latest logs:
     `/tmp/beer-setup-more-final.log`, `/tmp/beer-setup-more-core.log`; `/tmp/beer-setup-child.core` now describes
     THIS boundary (overwrites the prior metadata dump). Missing AllocateAndInitializeSid was also called and
     remains unsupported; must marshal its PSID* output to32 bits, not forward a native8-byte output pointer.
   - make test-native-loader passes including the final new signatures; full make test-input passes after TLS
     changes. git diff --check/editor diagnostics clean. All live services retained65s/6GiB caps and no inputs.
     No visible wizard or installation success. Unrelated concurrent graphics/NGX/loader edits left untouched.
   FOLLOW-UP, same date ("continue a bit moree"):
   - Implemented SendNotifyMessageW/A in shared USER32 and exported it with16-byte PE32 signatures. Same-owner
     calls run synchronously and return BOOL success, not WndProc LRESULT. Other-owner calls allocate bounded
     heap-owned sent messages and return without waiting or executing on the wrong thread. Owner pumps deliver
     them through process_sent_messages, not the posted-message queue/filter. Broadcast snapshots top-level
     windows excluding child/message-only windows; common system pointer messages reject ERROR_MESSAGE_SYNC_ONLY.
     This remains process-local like the existing window registry: cross-process HWND routing is not implemented.
   - Added PE32 AllocateAndInitializeSid44/FreeSid4 using the low-memory heap and exactly4-byte PSID* output.
     Exposed existing CheckTokenMembership12 (BOOL* output is already fixed-width); it follows the shared
     elevation/membership model, not an installer-specific administrator bypass. Dynamic membership lookup now
     succeeds rather than entering the installer's unsupported OpenThreadToken fallback.
   - Notification tests cover zero-LRESULT returning TRUE, invalid handles, pointer-message rejection, broadcast
     exclusions, and barrier-coordinated real worker delivery without a posted message despite a filtering pump.
     SID tests cover authority/subauthority bytes, zero-count SID, count>8 rejection, pointer/output canaries,
     FreeSid and actual shared administrator membership result. API bytes and USER32 export ownership checked.
   - Final run `/tmp/beer-setup-notify-final.log`: notification and SID paths passed. Child reads more embedded
     resources, then calls missing CreateDIBSection(dc0xdc000001,info0x15360ba0,usage0,bits_out0x1010fd90,...).
     It returns0 and Delphi raises0x0eedfade through missing PE32 RaiseException; unknown-thunk cleanup then jumps
     to EIP1. The initiating failure is unavailable DIB creation, not proof of corrupt compressed metadata.
     No visible wizard or installation. All launches65s/6GiB service-capped, no automated inputs/install flags.
   - make test-native-loader, make test-input, make test-native-sync PASS; editor diagnostics and diff-check clean.
     Logs `/tmp/beer-setup-notify-final-tests.log`, `/tmp/beer-setup-notify-input.log`, `/tmp/beer-setup-notify-sync.log`.
     No RE8/RE9 live gates in this increment; unrelated concurrent edits preserved. Shared native message dispatch
     changed, so full-game gates remain desirable before calling this broadly regression-tested.
   FOLLOW-UP, same date ("continue this"):
   - Implemented real anonymous PE32 CreateDIBSection24: separate low32 GDI creation path uses MAP_32BIT pixels
     shared directly by the guest and GDI. Surface records mmap length and releases with munmap on DeleteObject
     and bitmap-object allocation failure. Existing native DIB path keeps calloc/free. All surface cleanup sites
     use a single release helper; successful bitmap creation transfers ownership. No disconnected pixel copies.
   - Supported24/32bpp BI_RGB and canonical RGB bitfields only, top-down/bottom-up, DWORD row alignment. Rejects
     section-backed/palette-index/unsupported masks rather than silently pretending support; ignores offset when
     section is null per API. Bounds height before abs(INT_MIN), limits dimensions and checks whole low pixel range.
     Wrapper writes exactly4 ppvBits bytes (also clears on failure). GetObjectW now returns actual low pixel pointer.
   - Added PE32 CreateCompatibleDC4/SelectObject8/DeleteDC4/DeleteObject4 forwarding. Implemented and exported
     GetDIBColorTable16: supported true-color DIBs have no table, so returns0 without overwriting RGBQUAD buffer;
     indexed DIBs remain unsupported. Installer successfully loads two resource DIBs rather than raising there.
   - Following modal error path required real PE32 EnumThreadWindows12 (snapshots actual owner-thread top-level
     windows, excludes child/message-only, revalidates liveness before callbacks, does not hold lock in guest).
     Added observed activation/visibility/enabled/validity signatures via existing shared handlers. Enumeration
     callback bridge exercised live; host tests cover invalid callback and empty enumeration only.
   - Latest `/tmp/beer-setup-dib-clean.log`: readable application error "You must be logged in as an administrator
     when installing this program." Bootstrapper raw manifest contains requestedExecutionLevel=requireAdministrator.
     Shared beer_process_elevated currently scans only g_img/g_img_size; PE32 uses g_w32_image instead. Token/image
     manifest context and parent-to-child elevation propagation need proper generic investigation (no forced TRUE
     or installer-name bypass added). After dialog cleanup Delphi invokes missing RaiseException(0x0eedfade),
     unknown thunk unbalances stack and faults at EIP0x0eedfade. No working wizard or installation success.
   - Native-loader tests verify24/32bpp, both orientations, zeroed pixels, guest writes seen by GetPixel and SetPixel
     seen through guest pointer, DIBSECTION32 pointer/canaries, actual unmapping on deletion (mincore ENOMEM),
     native allocation compatibility, invalid height, section/mask rejection and ignored anonymous offset.
     make test-input PASS (includes native-loader); final reviewed native-loader rerun PASS. Logs
     `/tmp/beer-setup-dib-input.log`, `/tmp/beer-setup-dib-reviewed-tests.log`. Editor/diff checks clean.
     Runs65s/6GiB service-capped, no automated inputs. Shared GDI changes: RE8/RE9 live gates not run this increment.
   FOLLOW-UP, same date ("continue", token/resource increment):
   - Replaced lazy whole-native-image substring elevation scan with explicit architecture-neutral guest token
     initialization before TLS/entry. Bounded RT_MANIFEST24/ID1 extraction handles PE32 and PE32+; runtime
     libexpat.so.1 parses actual XML (quotes/whitespace/comments/namespaces/UTF-16), rejecting malformed XML/DTD.
     Expat is required when a selected manifest exists; absence fails explicitly, never guessed elevation.
   - Initial host launches retain the existing guest compatibility policy for requireAdministrator/highestAvailable;
     this is NOT UAC consent or Linux/root elevation. CreateProcess inherits an explicit primary token independently
     of handle inheritance, replaces stale private environment metadata, consumes it before guest code, and fails
     on environment-allocation failure instead of spawning with lost token state. A standard caller requesting a
     requireAdministrator child gets ERROR_ELEVATION_REQUIRED740; asInvoker preserves the parent's token.
   - Live confirms bootstrapper manifest level3 and actual extracted setup.tmp manifest level1 (asInvoker).
     Child inherits administrator guest token; old administrator-required dialog is passed without forcing
     CheckTokenMembership or adding executable-specific logic. Next native crash was FindResourceW narrowing a
     host stack string pointer through u32. Internal resource keys now retain uintptr_t; guest inputs stay DWORD.
     Added observed FreeResource4 forwarding to the existing obsolete Win32 no-op (unknown thunk damaged stack).
   - New tests cover both PE header formats, mapped/raw resource extraction, actual XML vs comments, UTF-16,
     malformed XML/DTD/ranges, explicit true/false inheritance and stale environment replacement. SID membership
     now tested against independently controlled token states, not the queried function itself. Named resource
     tests exercise FindResourceW/ExW with host stack strings above4GiB and verify FreeResource4 signature.
   - Native-loader final PASS; full input final PASS after all changes (/tmp/beer-security-final-input.log).
     Editor diagnostics and git diff --check clean. Live /tmp/beer-setup-token-final.log passes resource lookup, writes embedded
     DLL bytes to temporary file, then calls unsupported GetFileVersionInfoSizeW and RaiseException. Child exits139;
     no working wizard/install success. All runs65s/6GiB cgroup-capped, no automated inputs/install flags; no game gates.
   FOLLOW-UP 2026-11-20 ("continue", version-resource increment):
   - Exposed GetFileVersionInfoSizeW/A8 and GetFileVersionInfoW/A16 through the existing shared implementation.
     VerQueryValueW16 marshals its native pointer output through a temporary into exactly4 guest bytes;
     VS_FIXEDFILEINFO and DWORD length/handle outputs already have fixed-width layouts. VerQueryValueA is NOT
     exposed yet: the existing shared ANSI query doesn't convert Unicode string values to ANSI, so blindly
     forwarding it would advertise incorrect string semantics.
   - Fixed a shared backend bug: beer_pe_version_resource required a >=240-byte optional header even for
     ordinary PE32 files (224 bytes), so extracted32-bit DLL metadata was rejected. Reads only the necessary
     architecture-specific header fields, validates magic/directory count and bounds tree entries/leaf records
     against resource size; RVA ranges must be raw-file-backed, not zero-filled virtual tails or overflowing spans.
     Query parsing also bounds full values and terminated keys; key length is checked before comparing paths.
   - Added independent PE32/PE32+ fixtures with known version2.3.4.5, malformed/truncated headers/directories/data,
     query node overruns/unterminated keys and long subkey paths. Real PE32 wrapper tests check retrieved bytes,
     DWORD output canaries, query pointer identity, and all five new stdcall cleanup sizes.
   - Verified /tmp/beer-setup-version-final.log: extracted _shfoldr.dll version size0x394, GetFileVersionInfoW and
     VerQueryValueW all pass. Next actual failure is LoadLibraryW of the extracted DLL: PE32 DLL image loading is
     unsupported, then Delphi raises0x0eedfade through missing PE32 RaiseException and child exits139. This is
     NOT another version-resource failure or proof of a new corrupt metadata block. Read-only objdump confirms
     embedded SHFOLDER.dll is PE32 with real imports, HIGHLOW relocations and SHGetFolderPathA/W exports.
   - Build, final full make test-input (includes native-loader), standalone version ASan/UBSan tests PASS.
     Logs /tmp/beer-version-final-build.log, /tmp/beer-version-final-input.log. Editor diagnostics/diff-check clean.
     Live65s/6GiB cgroup caps retained; no automated inputs/install flags, no guest patches/fake DLL handles,
     no working wizard/install and no RE8/RE9 live gates in this increment. TLauncher remains paused.
   FOLLOW-UP 2026-11-20 ("continue", PE32 DLL-loader core):
   - Added separate wow32_dll.inc module registry and bounded i386 DLL mapper; does not touch native PE32+
     globals or replace the executable image. Checks file/header/section/directory bounds, keeps full zero-filled
     image storage below2GiB, applies HIGHLOW relocations, rejects unsupported relocation types when relocating,
     and sets final per-page protections from section flags (no blanket RWX mapping).
   - Resolves direct named/ordinal exports with bounded arrays/strings; forwarder strings fail explicitly instead
     of becoming code pointers. Binds only known-signature system imports; unknown/ordinal imports and guest-DLL
     dependencies fail before DllMain, with actual missing symbol diagnostics, never unknown arg_bytes0 thunks.
     Static DLL TLS and delay imports are explicitly unsupported; executable static TLS remains unchanged.
   - Calls actual PE32 DllMain attach/detach through w32_call, publishes module for lookup during attach, handles
     FALSE attach with detach/rollback/error1114, reference-counts loads and unmaps on final FreeLibrary. Separate
     recursive loader mutex serializes registry/refcounts and callbacks; recursive self-load during incomplete
     attach is rejected for now. LoadLibraryEx nonzero flags/file handles fail50 rather than silently ignoring them.
     GetModuleHandleA/W, GetProcAddress, FreeLibrary and GetModuleFileNameW recognize real DLL modules. ANSI
     GetModuleFileNameA for real DLL handles and broader DLL search/dependency behavior remain incomplete.
   - Added genuine i386 machine-code DLL fixtures: occupied preferred base forces relocation; DllMain writes
     through relocated data pointer and calls an imported API across32/64 mode; named and ordinal exports execute
     and return expected42. Tests cover attach-once/refcounts, detach side effects, actual munmap, attach rejection,
     bad sections/relocations/imports/entry, TLS/delay rejection, forwarder rejection, final RX permissions and four
     concurrent native refcount workers while a baseline reference is held. Child process isolates TEB/GS/LDT setup.
   - Live /tmp/beer-setup-dll.log maps/relocates the actual extracted _shfoldr.dll and reaches strict import binding.
     First missing PE32 surface is KERNEL32!EnumResourceLanguagesW (error127), so DLL initialization is correctly
     withheld; installer then invokes still-missing RaiseException and exits139. The target DLL is NOT successfully
     loaded yet; no working wizard/install. No guest patches, fake module handles, automatic clicks/install flags.
   - Final build and full make test-input including all DLL contracts PASS (/tmp/beer-dll-final-build.log,
     /tmp/beer-dll-final-input.log). Editor/diff checks clean. Live65s/6GiB cgroup caps retained; no game gates.
   FOLLOW-UP 2026-11-20 (SEH + _shfoldr + idp.dll findings; uncommitted, build OK, no tests added yet):
   - Added PE32 SEH (platform/wow32.inc w32_RaiseException/w32_RtlUnwind): FS:[0] chain walk with guest
     EXCEPTION_RECORD/CONTEXT32 (cdecl handler via w32_call), unwinding pops frames, unhandled filter then exit.
     Live: Delphi 0x0eedfade exceptions reach its handlers, MessageBox "Failed to load DLL" shown, no crash.
     Hardware faults (SIGSEGV in guest) are still NOT dispatched to SEH (w32_fault just exits).
   - Added EnumResourceTypes/Names/LanguagesW (wow32_win32.inc), FindFirstFile/NextFile/Close handle table
     (native handle is a 64-bit pointer; the zero-extended u32 handle crashed FindNextFileW at 0x5cb8d7b0),
     lstrcatA/lstrcpyA/ExpandEnvironmentStrings*/Get{System,Windows}DirectoryA/DisableThreadLibraryCalls forwards,
     RegOpenKeyA/RegCreateKeyExA/RegSetValueExA (ANSI->wide), IsBadWritePtr (/proc/self/maps), 32-bit
     SECURITY_DESCRIPTOR (20 bytes)/ACL helpers (InitializeSecurityDescriptor, SetSecurityDescriptorDacl, InitializeAcl,
     AddAccessAllowedAce, GetAce), SetFileSecurityW (validated, NOT applied), LookupAccountSidW (ERROR_NONE_MAPPED).
   - Live result (scratchpad run3): _shfoldr.dll now loads+attaches, wizard window "setup" created and shown. NEXT
     blocker: extracted idp.dll (Inno Download Plugin, 225 KB, copy kept at scratchpad/cap/idp.dll) imports WININET.dll
     (13: InternetOpenW/ConnectW/ReadFile/CloseHandle/SetOptionW/QueryOptionW/CrackUrlW/ErrorDlg, HttpOpenRequestW/
     SendRequestW/QueryInfoW, FtpOpenFileW/GetFileSize) -> "dependency WININET.dll is not a supported system module",
     LoadLibrary error 126, Delphi "Runtime Error (at -1:0)". Beer has no wininet at all (only WinHTTP).
     Also missing for it: CreateThread/ExitThread/ResumeThread, HeapCreate/Destroy, Get/FreeEnvironmentStrings(A/W),
     Console APIs (GetConsoleCP/Mode/OutputCP, WriteConsoleA/W), SetStdHandle, SetHandleCount, EnumSystemLocalesA,
     IsValidLocale/CodePage, LCMapStringA, GetStringTypeA, UnhandledExceptionFilter, user32 DialogBoxParamW/EndDialog/
     GetDlgItem/GetParent/GetDesktopWindow/MapWindowPoints/MessageBeep/MoveWindow/RedrawWindow, gdi32 GetTextExtentPoint32W.
   - Teardown crash: unknown imports (CoUninitialize, GlobalDeleteAtom, LocalFileTimeToFileTime, SetFileTime) still
     get arg_bytes=0 thunks and unbalance the stack (final eip=0x1010fd08 after GlobalDeleteAtom): add signatures.
   - Plan: add WININET system module (honest stubs returning failure/ERROR_INTERNET_* are acceptable since the
     installer only downloads optionally, or real WinHTTP-backed), then CreateThread, then the missing list.
   FOLLOW-UP 2026-11-20 (installer now INSTALLS: reaches file copy; silent run; all 8 extracted DLLs attach):
   Reproduce: `systemd-run --user --wait --pipe -p RuntimeMaxSec=65 -p MemoryMax=6G ... ./loader --prefix=<installer-test>
   /mnt/hdd1/Downloads/setup.exe /VERYSILENT /SUPPRESSMSGBOXES /LOG=Z:\\mnt\\hdd1\\Games\\inno.log /DIR=Z:\\mnt\\hdd1\\Games\\x`
   (the Inno /LOG file is UTF-8 and names the exact failing step; BEER_W32_TRACE=1 prints every API call with esp).
   - SEH done (see entry above). New: BEER_W32_DUMP=<hexaddr>:<hexlen>:<file> dumps guest memory when a fatal signal hits.
   - **Address space layout changed**: anonymous low allocations (heap arenas, stacks, TEBs, views) now go TOP-DOWN from
     0x7e000000 (g_w32_top); the range below stays free so DLLs get their preferred base. Packed DLLs (BASS.dll hard-codes
     0x11000000) are not relocatable; a bump allocator from 0x10000000 had been occupying exactly that. Initial ESP now leaves
     0x1000 bytes of headroom (code reads caller frames; the TEB64 sits right above the stack).
   - **Standard controls as data** (platform/win32_controls.inc, shared loader): per-window state for window text
     (WM_SETTEXT/GETTEXT/GETTEXTLENGTH in DefWindowProc, GetWindowText A/W + length), LISTBOX/COMBOBOX item lists (LB_*/CB_*),
     BUTTON check state + BM_CLICK, PROGRESS range/pos, EDIT basics. Nothing is drawn. Predefined classes now answer
     GetClassInfo (Delphi keeps their wndproc as DefWndProc) -- symptom before: "List item and visible item count
     mismatch". BEER_MAX_WINDOWS 64 -> 512. Bridges (32-bit wndproc -> native) 64 -> 256 and the generated macro that
     indexed them by octal-looking tokens (10,11.. instead of 8,9..) is replaced by generated per-slot functions
     (symptom: eip=0 in a wndproc after 8 subclassed windows). PostMessage(NULL,...) is now a thread message (WM_QUIT).
   - PE32 DLL support: static TLS (W32_TLS_SLOTS=64 vector per thread, slot 0 = exe, DLL slots registered at load, TLS callbacks
     on attach), data imports (_iob, _adjust_fdiv), VirtualQuery AllocationBase for images, system pseudo-modules now have an
     in-memory PE image with a sorted export table at their pseudo handle (packers walk exports instead of GetProcAddress),
     GetModuleHandleEx, CreateThread (guest threads: TEB32 created in the Beer thread body), file mappings placed below 4 GiB.
   - ~600 imports given signatures (platform/wow32_signatures.inc generated table + wow32_crt.inc): unknown imports used to get
     arg_bytes=0 thunks and corrupt the stack; known-unsupported ones now return a defined failure with correct cleanup.
     WININET (fails like an unreachable network), winmm/msacm32 (no devices), uxtheme (no theme active), imm32, flat scroll
     bars, msvcrt incl. x87 results (math in platform/wow32_math.c, built with SSE; operands/results move through FLD/FSTP,
     _ftol/_CIxxx supported), 32-bit SECURITY_DESCRIPTOR/ACL helpers, FindFirstFile handle table, LoadString A/W from the
     module's own RT_STRING resources (the native one returned 0 for guest modules, so every message text was empty).
   - Tests: tests/native_loader_contract_test.c gained wow32_controls_contract_test; static TLS test adapted. PASS.
   - CURRENT STATE: setup reaches "Installing the file" (writes unins000.exe/.dat) and then stops at
     `The source file "C:\Windows\Temp\is-*.tmp\vc_redist.x86.exe" does not exist` (log: "64-bit Windows: No" although
     IsWow64Process returns TRUE and Wow64Disable/RevertWow64FsRedirection now exist -- Inno 5.5.1 still decides "No"; its
     x86 vs x64 redist branch follows from that). Not understood yet: what else Inno's IsWin64 test needs (check
     GetNativeSystemInfo layout bytes, GetProcAddress results at start-up, IsWow64Process2).
   - Open / not done: ISDone unpacking of fg-01.bin (17 GB, never reached), hardware faults (SIGSEGV/SIGFPE in guest) are not
     dispatched to SEH, GetThreadContext/toolhelp/IOCP/COM objects unsupported, no drawing of any control (UI invisible),
     CreateThread'd guest threads only tested through contracts (ExitThread from a guest thread untested), SetFileTime and
     SetNamedSecurityInfo are accepted without effect, ordinal imports of shell32 (#175) unavailable.
   FOLLOW-UP 2026-11-20 (later: install flow runs to ISDone/unarc; Inno /LOG based):
   - "64-bit Windows: No" was Inno 5.5.1 requiring GetSystemWow64DirectoryA + RegDeleteKeyExA/Wow64 FS-redirection procs
     (now present) -> "Yes". Beer registry is now WRITABLE in memory (RegCreateKeyEx/SetValueEx/DeleteValue/DeleteKey, A+W;
     the old stubs returned 5 and made Inno abort at AppCompatFlags\Layers); not persisted yet. ProgramFilesDir*/CommonFilesDir*
     seeded. IShellLink/IPersistFile COM object for 32-bit callers (wow32_shelllink.inc; Save writes a small text file, Linux has
     no .lnk). Silent run with `/COMPONENTS= /TASKS=` completes "Installation process succeeded" (files, shortcut, uninstaller).
   - Default selection still tries to copy {tmp}\vc_redist.x86.exe/x64 (IDP download components, nothing downloads): with
     `BEER_MSGBOX_AUTO=ignore` (new knob: answers message boxes without showing them; "abort" cancels) the run passes them.
     Note: unsuppressed message boxes open a real Beer dialog and wait for a click (a /VERYSILENT run looks hung).
   - Fixed: alloc_teb_for_thread dereferenced g_img (NULL in WoW32) when ISDone created a thread; GetModuleFileNameA for DLL
     modules (ISDone derives unarc.dll's folder from it; it was loading from a stale temp dir); LoadStringA/W; PostMessage(NULL).
   - msvcrt surface for unarc.dll (stdio, fd I/O, wide file ops, time, sscanf, setjmp/longjmp in the msvcrt jump-buffer layout,
     _pctype/__mb_cur_max data, atoms). `python3 chk.py` style check: every import of the extracted PE32 DLLs must be in
     wow32*.inc (done for all 26 DLLs incl. unarc.dll, CLS-*.dll, zlib1.dll, packjpg_dll*.dll).
   - CURRENT STOP: ISDone's worker thread (unarc.dll 0x61080000) probes the largest VirtualAlloc(MEM_RESERVE) block by halving
     from 0x7fffffff; our top-down low allocator (g_w32_top only moves down, floor 0x20000000) succeeds at 0x20000000, the
     guest frees it, then the thread jumps to eip=0x7fff (fault after VirtualFree(0x20000000) at unarc rva 0xaaf4).
     Not diagnosed: the address-space probe likely needs a real first-fit/reuse allocator (freed regions should lower
     fragmentation) and maybe a larger usable range (LARGEADDRESSAWARE is not honoured; limit 0x7fff0000); the follow-up
     crash needs unarc disassembly around the callers of rva 0xaad2/0xaa98 (alloc/free wrappers). Repro: MSGAUTO=ignore, run with
     /VERYSILENT /LOG=... /DIR=Z:\mnt\hdd1\Games\x; BEER_W32_TRACE=1 prints api calls with esp and return addresses.
   - Not done: the actual game unpack (17 GB fg-0*.bin) never started; GUI wizard invisible (no drawing); persistence of the
     registry; Run entries (cmd.exe, QuickSFV.EXE case-insensitive CreateProcess, ShellExecute) fail with codes 2/120.
   FOLLOW-UP 2026-11-20 (evening; unpack now runs unarc -> external RAZOR + CLS-srep stages; uncommitted):
   - eip=0x7fff root cause: GlobalMemoryStatus was W32_FWD'd, so the 64-bit impl wrote 56 bytes of SIZE_T fields into
     the guest's 32-byte MEMORYSTATUS and overwrote unarc's return address (high half of total_virtual = 0x7fff).
     WoW32 now has its own GlobalMemoryStatus/Ex (non-LAA clamps, virtual = real free gaps below 2 GiB).
   - Low allocator: w32_map is first-fit over /proc/self/maps (top-down in 0x20000000..0x7e000000, then below), so
     freed space is reused; unarc's address-space probe used to drive the old watermark to the floor (TEB alloc died).
   - SetFilePointerEx (LARGE_INTEGER by value = 2 DWORDs) had been forwarded per-DWORD: every seek > 4 GiB broke.
   - CRT fds 0/1/2 are now the guest's own (g_w32_std); _dup2 returns 0 (MSVCRT; unarc treated POSIX's 1 as failure),
     _write writes fully, _read retries EINTR, and the guest's redirected std fds become a CreateProcess child's
     stdin/stdout/stderr (w32_child_std_fd). BEER_W32_TRACE=ret also prints results.
   - Named events are cross-process ($XDG_RUNTIME_DIR/beer/objects, flock liveness); named shm mappings got the same
     liveness rule (stale /dev/shm objects were reused). Child image name keeps the caller's spelling (_BEER_IMAGE_NAME):
     CLS-srep_x64.exe builds IOEvent_<its name><n> from GetModuleFileName.
   - 64-bit side: DLLs without a reloc dir and without RELOCS_STRIPPED load anywhere (UPX DLLs, razor.dll);
     ReadFile(STD_INPUT_HANDLE); GetCPInfoEx, Char{Upper,Lower}{W,BuffW}, thread UI languages, EnumCalendarInfoW (fails),
     NetApiBufferFree, Var* (DISP_E_TYPEMISMATCH); main-exe msvcrt.dll imports go to the UCRT like guest DLLs'.
     BEER_GETPROC_DISCOVER=1 lists every missing GetProcAddress name in one run (UPX stubs stop at the first NULL).
   - FOLLOW-UP 2026-11-21: Beer x64 msvcrt layer (loader.c msvcrt_export): data exports are Beer variables
     (MsvcrtData, filled by __getmainargs), msvcrt _iob/__iob_func (48-byte FILEs) translated to UCRT streams in the
     bridge thunks ('F'/'S' args), puts/printf family bridged. rz decodes byte-exact vs Wine (2.3 GB). Also: CLS.ini
     readers (GetPrivateProfileString/Int A+W, 32- and 64-bit), WriteFile loops on short pipe writes, GetFileType
     reports pipes/files, console CP 0 without a tty, child stdout pipe: loader logs -> stderr (_BEER_GUEST_STDOUT,
     BEER_LOG_TO_STDERR) and msvcrt stdout text -> stderr (rz's progress text corrupted srep's input),
     BEER_STDIO_TEE_DIR diagnostics. Unpack reached 8.2 GB, then STALLED: next decoder `sifu.exe c0 - -` (32-bit)
     crashes at startup (eip 0x4506f4, fault 0xfffffffe, right after unimplemented HeapSetInformation) and setup.tmp
     waits forever for it (child exit not noticed). NEXT for the unpack.
   - Inno wizard UI (2026-11-21): child windows of Beer-drawn windows are composited onto their top-level surface
     (beer_other_present / beer_compose_children), Beer draws a caption + close button (drag to move), mouse hit-tests
     the deepest child, SetCapture/SetFocus/GetFocus for these windows, standard controls paint (win32_controls.inc),
     GDI: system colours, CreateBrush/PenIndirect, MoveTo/LineTo, window/viewport origins, clip rect,
     SaveDC/RestoreDC, RectVisible/GetClipBox, FreeType text (platform/win32_gdi_text.inc; Wine's tahoma.ttf etc.).
     Language dialog and welcome page render like Windows. Open: Info page RichEdit (EM_STREAMIN), keyboard input to
     dialogs (override-redirect surfaces get no X focus), combo drop-down list, test the remaining pages.
   NEXT: PE32 resource-enumeration callbacks and remaining real _shfoldr imports, plus proper RaiseException/SEH;
   do not treat the later damaged EIP as root cause.
   Resource-string pointer-width paths (LoadStringW capacity0), indexed DIBs/sections,
   worker threads/DLL loading and unknown-stdcall failure policy remain incomplete. TLauncher stays on hold.
  Chained Together: **RESOLVED 2026-11-17, user confirmed solo gameplay works.** The earlier lobby diagnosis
  was superseded: missing SteamNetworkingSockets identity and real P2P listener/poll-group support blocked
  the solo listen server. See the resolution at the top; multiplayer remains unverified.
0e. **Onimusha gameplay stutter (2026-11-14, user: "investigate stutters in onimusha").** Symptom: 50-2300 ms
   hitches while moving; otherwise 120 fps. `BEER_BD12_HITCH=40 BEER_BD12_PROF=1` (log oni_stutter1): every gameplay
   hitch has pso>0 (e.g. pso=4066ms/7, 1258ms/28; 4-21 s of compile per 2 s window across the game's worker threads,
   ~100-600 ms per pipeline = driver cache misses); the render thread is idle, waiting in msvcp140 (0x7ffff5b722c5,
   condition variable) on the game's own compile job. Cause this time: all NVMe NTFS partitions mounted READ-ONLY
   since boot (Windows fast startup / hibernation; same as 2026-11-11), so the NVIDIA cache (GLCache last written
   2026-11-13 02:44), Beer's translation cache and the game's shader.cache2 save nothing: every new pipeline
   compiles cold on every launch. Loader warning was present (`[SHADER-CACHE] WARNING ... not writable`).
   RESOLVED after remount rw (user: "yeah good now"; log oni_stutter2): NVIDIA cache grew 554 -> 646 MB, pipelines
   now hit the cache (pso=22.5ms/45, ~0.5 ms each), steady 120 fps. Leftover rare hitches 40-180 ms: one
   vk-submit=77 ms/14 (driver), descriptor-copy/view-create bursts 2-7 ms on streaming frames. Not chased yet.
0f. **Manager improvements (2026-11-14, user requests).**
   - Every path setting has the exe-picker file dialog (`add_path_picker` in manager/beer_manager.py): loader binary,
     vkd3d library, shader cache folder, Steam provider, DLSS/NGX folder, extra DLL folders (appends with ':').
   - Symptom "overlay opacity ignored in every game except RE8": BGRA8/RGB10A2 back buffers take the direct-blit present
     path, whose overlay was a plain buffer->image copy (opaque). Now frames with a translucent overlay go through the
     upload image + post pass that blends (`beer_overlay_translucent()`, vulkan_presenter.c), like screenshots.
   - **Frame breakdown** (manager "Frame…" button, manager/frame_window.py): control command
     `gfx_frame_capture {"dir"}` (+ `gfx_frame_capture_status`) arms the BD12 trace + render-target capture for the
     next present without env vars, writes PPMs (scale 2, depth up to 17 MP) and `done`; the window shows every pass
     in order with stepping/playback. Depth files are now named `rt<pass>_dp<n>_...` so they sort with their pass.
     Verified on the RE8 title (38 pictures, game kept 258 fps, two captures in a row).
0g. **Upscaler override roadmap (2026-11-14, user order: 1, 4, then 2/3; after finishing DXR).**
   1. Per-game internal-resolution ratio (any %, DLAA, custom WxH) + DLSS preset override for games with DLSS
      (answer the game's optimal-settings query; RE9 first).
      Same step (user): the low-memory guard (item 0h).
      DONE 2026-11-14 (resolution + preset): platform/win32_ngx.inc wraps the NGX core (_nvngx.dll) exports
      Get/AllocateParameters + CreateFeature (GetProcAddress on the guest DLL, only when an override is set);
      replaces "DLSSOptimalSettingsCallback" with Beer's (calls the real one, then reports OutWidth/OutHeight and
      Dynamic.Min/Max from BEER_DLSS_RATIO=<percent> or BEER_DLSS_RENDER=WxH; 0x0 = unsupported mode kept), and at
      CreateFeature sets PerfQualityValue to the matching mode (100% = DLAA) + every DLSS.Hint.Render.Preset.* from
      BEER_DLSS_PRESET=<letter|0>. NVSDK_NGX_Parameter vtable (MSVC reverses overloads; verified in the driver DLL
      via RTTI .?AUNVSDK_NGX_Parameter_D3D12@@): Set 0 void* / 3 int / 4 uint / 5 double / 6 float / 7 ull, Get 8
      void** / 11 int / 12 uint / 13 double / 14 float / 15 ull, 16 Reset; only integer slots used (loader.c no SSE).
      Verified RE9 (Streamline): Balanced 1485x835 -> 1280x720 at 50%, DLSS created mode 0 preset K (11).
      Live since 2026-11-14 (user): control settings dlss_ratio (milli-percent, 10..100, 0 = off) / dlss_width /
      dlss_height / dlss_preset (-1 game, 0 DLL default, 1=A..) in beer_control.c, seeded from BEER_DLSS_*; the NGX
      wrappers are always installed and read them on every optimal-settings query / CreateFeature, so a change applies
      when the game next asks (switch its DLSS mode or resolution). Manager: DlssControls (override switch, 10-100%
      slider with UP/P/B/Q/UQ/DLAA marks, custom WxH box that overrides the slider, preset) in game settings and,
      live, in an expander on the running card (debounced "set" commands, remembered per game).
      Bugs found while testing live (2026-11-14, Onimusha): (1) FREEZE: every control "set" called apply_time(), and
      the first clock change makes every guest clock read take a mutex; a guest thread suspended (SuspendThread signal)
      inside a clock read held it -> all threads asleep. Fixed: only time_scale/paused call apply_time, and
      beer_time.c reads are lock-free (seqlock). (2) DEVICE LOST (Xid 13 SKEDCHECK36 in a compute dispatch, Streamline
      "Failed to signal on the command queue", "Fatal D3D error (1, E_FAIL)"): render 736x414 (28.7%) is below DLSS's
      minimum (UltraPerformance 33.3%)? NOT proven: DLSS runs below 33% elsewhere (DLSSTweaks users run 20-25%), and
      both incidents followed an in-game video end (MF EOS) with DLSS-FG/Reflex active. A floor was added and then
      removed on the user's objection; the reported minimum is only logged now.
      Live size changes only reach a game when it asks DLSS again: Onimusha fetches all six mode sizes once at start
      and caches them, so slider moves don't apply (next idea: "Apply now" = nudge the output size so the game
      re-queries; first check whether a manual resolution change re-queries).
      GPU faults traced to the mode switch (2026-11-14): Beer changed PerfQualityValue to the mode "matching" the size;
      80.5% -> DLAA with a 2062x1160 input (Xid 32 freeze), 28.7% -> UltraPerformance below 853x480 (Xid 13 device
      lost). Now the game's mode is kept, as DLSSTweaks does; only size + preset are overridden. User: live size
      changes apply after toggling DLSS off/on in the game.
      "No upscaling" (user, 2026-11-14): DLSS model choice "none" -> dlss_bypass (live, per frame) / BEER_DLSS_PRESET=
      none; NVSDK_NGX_D3D12_EvaluateFeature is wrapped and, for super-sampling handles, replaced by
      bd12_debug_stretch (vkCmdBlitImage, linear, Color subrect -> Output, GENERAL layout) in the game's command list. OPEN: find the real cause (A/B: 25%
      with frame generation off vs on; no override through the same video transition).

   4. Output above the monitor (DSR-like): offer a larger display mode, downscale in the presenter with a proper filter.
   2. FSR 3.1 ffx-api -> DLSS (Beer-built amd_fidelityfx_dx12.dll; Beast = FSR-only test, Onimusha to A/B vs native
      DLSS). Needs a user-supplied nvngx_dlss.dll for FSR-only games.
   3. Split FSR DLLs (amd_fidelityfx_loader/upscaler_dx12: RE9, PRAGMATA, Forza), XeSS -> DLSS, FSR 3.0 (GoT).
   Not planned: statically linked FSR (exe patching); FSR FG -> DLSS-G (keep game FSR FG).
   5. **Recording/streaming - (b) and (c) BUILT 2026-11-20** (platform/beer_capture.c, manager/capture_page.py; ffmpeg
      child process fed through sockets; GPU scale + 6-slot readback ring in vulkan_post.c, frame-tagged collection for
      the Vulkan mapper; game audio tapped after each pa_simple_write; "game time" timeline records slowed play at normal
      speed without sound). Verified: harness (NVENC/x264/x265/SVT-AV1, local RTMP server, tee copy, stop in 300 ms,
      440 Hz tone exact, no dropouts) and vkclear through the real loader. Not done: (a) replay buffer, hotkeys, HDR.
      Original note (user, 2026-11-14: after the upscaler work; scope = these three only, no webcam/scenes):
      (a) replay buffer (last N s in memory, save on hotkey), (b) manual recording MP4/MKV (HDR = 10-bit HEVC/AV1),
      (c) RTMP streaming (Twitch/YouTube). Capture the present image before the overlay; game-only audio from the
      WASAPI render path (same tap as BEER_WASAPI_DUMP), optional mic via PipeWire; NVENC through dlopen'd ffmpeg 8
      (libavcodec.so.62) or Vulkan video encode (VK_KHR_video_encode_h264/h265/av1 present); GPU RGB->NV12/P010
      in the post pass; manager page + hotkeys. Optional at runtime (no hard ffmpeg dependency; ARM64 unaffected).
0h. **Low-memory guard - BUILT 2026-11-14** (beer_control.c memguard_thread; overlay alert banner beer_overlay_set_alert;
   manager warning row + Continue + desktop notification + per-game settings). Every 0.5 s: MemAvailable and the cgroup
   room under min(memory.max, memory.high). Trigger (not in the first 10 s, not within 60 s after Continue): banner +
   10 fps cap, then after 0.7 s the clocks freeze ("paused" parks clock-reading threads incl. the render thread, so the
   banner is drawn first and stays as the last frame). Continue = memguard_resume or unpausing. Settings: memguard,
   memguard_free_mb (1024), memguard_margin_mb (300), memguard_auto_resume (+512 MB / 2x margin hysteresis); env
   BEER_MEMGUARD*, status JSON "memguard". Tested on RE8 with BEER_MEMGUARD_FREE_MB=60000: pause, status, Continue OK.
   Manager (user, 2026-11-14): per-game "Memory" group (memory cap: systemd-run --user --scope, MemoryMax=cap,
   MemoryHigh=94%, MemorySwapMax; same PID so tracking/control socket unchanged) + the guard settings; the DLSS and
   Memory groups now sit above "Loader options".
   Original idea (user, 2026-11-14; done together with upscaler step 1, the resolution override):
   When system RAM is about to run out (MemAvailable, /proc/pressure/memory, cgroup memory.current vs max/high) or a
   user-set amount is reached: freeze game clocks (existing "paused" setting), drop to ~10 fps, draw a "Low memory -
   game paused" banner (even with the overlay hidden), manager notification with Continue + live memory readout; per
   game threshold / on-off / auto-resume when memory recovers (hysteresis). Optional hard freeze (suspend the process,
   e.g. cgroup freezer) if usage keeps climbing - then only the manager can show the message.
0i. **Steam provider silently loses its Steam connection (2026-11-14).** Symptom: an official-session game (Onimusha
   DEMO) fails to start from the manager: log stops at `GetISteamGenericInterface(STEAMAPPTICKET_INTERFACE_VERSION001)`
   (hang) or steamdrmp.dll calls TerminateProcess(54). `beer-steam serve` still reported state "signed_in" but an
   `app_ticket` request got no answer (cm_request waits 20 s). Restarting the provider fixed it (ticket in 0.4 s).
   TODO: provider should notice a dead CM connection (heartbeat / unanswered request) and reconnect + retry, and
   report "reconnecting" instead of signed_in; the loader should not hang the game on a stalled ticket.
0j. **Onimusha: ~160 ms spike every ~10 s in gameplay (2026-11-14, user: "tiny spike every few seconds").**
   Pattern: one hitch every ~1165 presents (~10 s at 120 fps with FG); presenting thread waits in sl.common.dll for
   the GPU, 150-500 minor faults per spike; every spike directly follows `[MF] IMFSourceReader::ReadSample ... -> EOS`
   (a looping in-world video). Cause: SetCurrentPosition restarts the ffmpeg decoders with fork() x2; forking a
   ~5 GB, ~80-thread process copies page tables and write-protects all memory -> every game thread faults, ~150 ms
   stall. Fix: media_foundation.c mf_spawn_ffmpeg = posix_spawnp (CLONE_VM|CLONE_VFORK, no address-space copy).
   Ruled out on the way: malloc_trim (now logged when >2 ms: 0.0 ms), pipeline-cache save (300 s), VRAM (13.8/16 GB).
   BEER_BD12_GPU_PROF caused a device loss in Onimusha gameplay (profiler unusable there; open).
   After posix_spawn: 160 ms -> 40-70 ms per loop, minflt 0 (ffmpeg start + first-frame latency: the game's video
   job waits for frame 0). Fix: a reader rewound once keeps a spare decoder pair started from the beginning
   (MfDecoderPair spare; 1 MB video pipe so it decodes ahead); the next SetCurrentPosition swaps it in. Run 5 with the
   wait-idle fix: 22 video loops, 0 device lost, 0 Xid. Run 6 with the spare: 21 loops, 0 device lost, 0 Xid; only 2 of
   the last 8 loops still followed by a 40-50 ms hitch (before: nearly all). User: "much better now".
   HANG/FAULT at scene changes (same day, several runs): GPU Xid 32 ("corrupted push buffer", 19:25 and 19:59) and
   Xid 13 (17:26), each right after the Vulkan presenter recreated its swapchain at the same size following a video
   EOS; the game then waits on a fence forever (SIGUSR1 dump: "bd12 lane 0 submitted=71771 retired=71445").
   Earlier blamed on the DLSS mode switch and on the MF change, wrongly. Cause: destroy_swapchain() and the post
   pass's prepare_images()/screenshot resize called vkDeviceWaitIdle with no queue lock, while BD12 submits on
   several queues from other threads (vkDeviceWaitIdle requires host access to ALL queues). Fix:
   beer_vulkan_device_wait_idle() takes every queue lock (index order) around it. Method: `kill -USR1 <pid>` prints
   Beer's per-thread stacks/waits into the log (no ptrace needed); kernel journal for Xid.
   Also fixed: low-memory guard counted the cgroup page cache (3.7 GB of game files) as usage -> false "close to its
   memory cap" pauses at 5 GB real; now memory.current - (file - shmem).
0k. **Onimusha runs out of VRAM and crashes (2026-11-15, user, own save in prefix "Onimusha").**
   Symptoms: "Fatal D3D error (6, E_OUTOFMEMORY, 0x8007000e)" after ~1 min; nvidia-smi ~15 GB of 16 even at DLSS 50%.
   Findings: (1) DXGI QueryVideoMemoryInfo reported only BD12 DEFAULT heap bytes (1.7 GB while 13.8 GB in use) ->
   now the driver's VK_EXT_memory_budget usage/budget (beer_vulkan_memory_budget, 100 ms cache;
   BEER_DXGI_HEAP_USAGE_ONLY=1 = old). (2) With real figures the game still fills to the budget: heaps ~10.5-11 GB +
   Beer overhead ~2.4-2.8 GB (58k live pipelines ~40 KB VRAM each; upload heaps ~0.7 GB in ReBAR VRAM; block slack)
   -> hard OOM: NVIDIA Linux refuses device-local allocations where Windows demotes to system memory.
   Fixes (built after the run): DEFAULT heap allocation falls back to plain system memory on
   VK_ERROR_OUT_OF_DEVICE_MEMORY ("[BD12] VRAM full: heap ... placed in system memory"), budget reported 1 GiB below
   the driver's; BEER_BD12_RELEASE_PIPELINES=1 cut live pipelines 58k -> 19k (not default yet; decide after test).
   New diag: the 5 s DXGI log line shows heaps + driver blocks + dedicated MiB.
   User asked to cut Beer's ~2 GB extra (manager run, no env: process 13.1 GB = heaps 10.3 + block slack 0.6 +
   other 2.0; the game streams past the budget, so headroom alone does little). Done: UPLOAD heaps go to system
   memory once usage > 80% of the budget (upload_memory_type; ReBAR stays for early/hot ones); new compile-at-create
   pipelines are warmed+released above 85% (keep_pipelines, re-checked every 64); DEFAULT sub-allocation blocks
   256 -> 128 MB. Not done (unsafe): evicting already-live pipelines (recorded-but-unsubmitted lists reference them).
   Beer vs Wine, same save + settings (user, 2026-11-15): title screen Wine 2.4 GB vs Beer 6.4-6.7 GB; in game Beer
   14.3 GB. Causes found: (a) committed images rounded to 64 KiB + pow2-of-size alignment in blocks: 5.6 GB driver
   memory for 3.9 GB heaps -> bd12_heap_create_for_image packs at the image's own alignment (>= 256 B and
   bufferImageGranularity; BEER_BD12_IMAGE_64K=1 = old): Onimusha title 6.6 -> 5.07 GB, RE8 title 1.96 -> 1.66 GB;
   (b) GetResourceAllocationInfo always reported >= 64 KiB for textures; D3D12 small-resource placement (4 KiB when
   requested, not RT/DS, not MSAA, <= 64 KiB, driver alignment <= 4 KiB) now honoured, so engines packing small
   textures into their own heaps (RE Engine) use far less. Measure Onimusha again after (b).
   (b) did not change the title (game heaps still 3.88 GB). The Wine comparison was UNFAIR: DXVK's dxgi "Hiding
   actual GPU" reported AMD 1002:73df (RX 6700 XT), so under Wine the game ran without DLSS/DLSS-G/Reflex/Streamline.
   Beer with the same AMD spoof (BEER_SPOOF_GPU_*): title 3.26 GB (heaps 2.45 GB) vs Wine 2.4 GB -> Beer's real
   overhead ~0.9 GB at the title; the NVIDIA path (DLSS + frame generation) adds ~1.8 GB on its own (5.07 GB).
   Remaining Beer overhead: block slack (driver 3.1 GB for 2.45 GB heaps) + pipelines/descriptors.
   GAP MOSTLY CLOSED (2026-11-15 evening): new "[DXGI] default pool: ..." diagnostic (bd12_mem_pool_report) showed
   ~690 MB free in DEFAULT blocks at the title: 128 MB spare + ~565 MB of bin-packing waste (heaps up to 32 MiB carved
   from 128 MiB blocks; ~33 MB per block that a big heap no longer fits; no leak, LOST 0). SUBALLOC_MAX 32 -> 8 MiB
   (bigger heaps get exact-size memory): title (AMD spoof) 3.29 -> 2.73 GB vs Wine 2.4 GB; pool now 8 blocks, free
   ~170 MB incl. the spare. Remaining ~0.3 GB: spare block 128 MB + non-heap ~110 MB + driver rounding.
   In-game near full (manager run, real NVIDIA + DLSS FG): heaps 12.56 GB (game streams past budget), driver slack
   ~0.2 GB, non-heap ~2.1 GB = mostly UPLOAD heaps in resizable-BAR VRAM (1.15 GB blocks + up to 0.68 GB dedicated);
   19k live pipelines (~0.3 GB). New counters in the 5 s log: "[DXGI] non-heap: N live pipelines, upload in VRAM ...".
   Fix: ReBAR upload capped at 1/16 of the VRAM heap (vkd3d-proton's heuristic; BEER_BD12_REBAR_UPLOAD_MB), applied
   only when usage > 60% of the budget so roomy games are unchanged (user: "do not let these changes affect re8").
   RE8 check: cap never hit, 366 fps, upload in VRAM 128 MB, 158 pipelines.
   (older) OPEN (user, 2026-11-15: "there is still a GB difference and that needs checking"): Beer (AMD spoof) 3.26 GB vs
   Wine 2.4 GB at the Onimusha title, same save/settings. Leads, in order: (1) sub-allocation slack: 3.1 GB driver
   memory for 2.45 GB heaps (~0.65 GB): game heaps and buffers still use pow2-of-size alignment (up to 4 MiB) and
   64 KiB committed-buffer rounding; per-block free lists, one spare 128 MB block per type; (2) non-heap memory
   ~0.2 GB (pipelines, descriptor buffers, swapchain); (3) compare per-category with vkd3d-proton's own logs
   (VKD3D_DEBUG / memory info) at the same screen. Method: Beer launch with BEER_SPOOF_GPU_NAME='AMD Radeon RX 6700 XT'
   BEER_SPOOF_GPU_VENDOR=1002 BEER_SPOOF_GPU_DEVICE=73df BEER_SPOOF_GPU_VRAM_MB=16376 (matches DXVK's report), wait
   45 s at the title, read the 5 s DXGI log line + nvidia-smi --query-compute-apps.
   RESOLVED 2026-11-15 evening: the blue squares are FSR FRAME GENERATION artifacts, not the packing changes. User:
   squares with FSR FG selected in-game, gone after switching to DLSS FG. Evidence: neither BEER_BD12_SMALL_RESOURCE=0
   nor BEER_BD12_IMAGE_64K=1 removed them; new placement check ("[BD12] placed image needs ... but allocation info
   said") logged 0 mismatches in gameplay; frame breakdown at the spot showed a clean G-buffer. -> see FSR FG item.
   (old note) REGRESSION to resolve FIRST (user screenshot 2026-11-15 05:54, Kyoto bamboo area): small dark-blue squares
   scattered over the image (texture corruption) after tonight's packing changes. No VRAM fallback was active in
   that run (no "VRAM full"/"VRAM at" lines). Suspects: (1) D3D12 small-resource 4 KiB alignment in
   dev_get_allocation_info (game packs small textures 4 KiB apart; overlap if the created image is larger than the
   estimate) -> A/B with BEER_BD12_SMALL_RESOURCE=0 (switch built 05:56, NOT tested yet); (2) committed-image packing
   (bd12_heap_create_for_image) -> A/B with BEER_BD12_IMAGE_64K=1. Same run showed the packing working: 11.15 GB
   driver memory for 11.0 GB heaps (slack ~0.1 GB, was ~0.6). If (1): compare bd12_image_requirements() with the
   VkMemoryRequirements of the image actually created for placed resources (log mismatches), or drop small-resource.

   Also: a null-object crash at RVA 0xf541fe0 ~25 s after loading the save in my gamerun launches only (Wine OK,
   the user's manager launch OK); CoCreateInstance of unknown CLSID 271c3902-6095-4c45-a22f-20091816ee9e now returns
   REGDB_E_CLASSNOTREG (was E_FAIL), still crashed in gamerun -> cause open (env/timing difference vs manager).
0l. **FSR 3 frame generation renders small dark-blue squares (Onimusha, 2026-11-15) - PARKED (user: "ignore fsr fg for now, just record"; use DLSS FG).** Symptom: scattered navy
   ~8-16 px blocks over the frame (screenshot: Kyoto bamboo area) with FSR FG on; DLSS FG is clean. Onimusha ships
   amd_fidelityfx_dx12.dll (FSR 3.1 ffx-api). Not memory layout (A/B switches + placement check clean). Ideas: FG
   compute shaders (optical flow / interpolation) hitting a Beer translation or binding gap (wave intrinsics,
   16-bit types, typed UAV loads, sampler feedback?), NaN/uninitialised resources, or present/swapchain hooks
   (ffxReplaceSwapchainForFrameinterpolation / FSR's own swapchain proxy). Next: frame-capture with FSR FG on,
   then BEER_BD12_CAPTURE_CS on the FG dispatches; compare with Wine (FSR FG works there with the AMD-spoofed GPU).
0m. **General mod API in the manager (user idea, 2026-11-16; queued after the upscaler work unless moved).**
   NOT speedrun-specific (user: e.g. "just enemy health visible in RE8"; speedrun timers are only one possible mod).
   Building blocks over the existing per-game control socket: versioned documented protocol v1 (mem_*, obj_*,
   overlay_*, gfx_*, post_*, set/status/key, frame capture); Python SDK `beer_mod` (read/write, pointer paths,
   value search, overlay text/value boxes, on_frame/on_start/on_exit/hotkey events, speed/pause/cap, key injection,
   shader-constant tweaks, screenshots); event stream (subscribe instead of polling); mod-drawn overlay boxes;
   manager "Mods" page (~/.beer/mods/<mod>/ with manifest: name, version, games; enable per game; per-mod log;
   settings panel generated from the manifest). Mods run out of process (cannot crash the game). Docs: reference per
   command, SDK guide, example mods (RE8 enemy-health display, a stat watcher / practice hotkeys). Limits: addresses
   are per game/version (use the Memory window + pointer paths); no save states; memory/input features labelled and
   off for online/anti-cheat games.
0d. **TLauncher (Minecraft launcher, Java) under Beer with a Windows JRE (2026-11-14, user: "try launching this with
   loader", "implement the imports", "win jre", "continue with memory cap").** Exe:
   `/mnt/FE5007855007443D/Users/MSI/AppData/Roaming/.minecraft/TLauncher.exe` (32-bit bootstrapper -> WoW32 layer ->
   starts the Windows JRE `javaw.exe`, 64-bit, HotSpot 25.411 = 1.8.0_411, `/mnt/FE5007855007443D/Program Files/Java/jre-1.8`).
   Prefix `~/.local/share/beer/prefixes/tlauncher`. Memory cap: 6 GiB cgroup + `BEER_PHYS_MB=6144` (my reading of
   "memory cap"; ask the user if another cap was meant).
  Capped run: use a transient SERVICE, not a scope/parent-only timeout: the parent exits in ~0.1 s and JVM
  children detach. Delete only the prefix's stale doubleRunningProtection.txt before a fresh run (otherwise a
  warning dialog reaches the still-incomplete Swing icon path). From the Beer directory:
  `find "$HOME/.local/share/beer/prefixes/tlauncher" -name doubleRunningProtection.txt -delete;
  systemd-run --user --unit=beer-tlauncher-check --wait --pipe --collect --service-type=exec
  -p WorkingDirectory="$PWD" -p ExitType=cgroup -p RuntimeMaxSec=100 -p MemoryMax=6G -p MemorySwapMax=0
  /usr/bin/env DISPLAY=:0 BEER_PHYS_MB=6144 "$PWD/loader" --renderer=vulkan
  --prefix="$HOME/.local/share/beer/prefixes/tlauncher" "<TLauncher.exe>" > /tmp/tl.log 2>&1`
   DONE:
   - WoW32 import layer (platform/wow32.inc, wow32_win32.inc), fake module handle table, `BEER_W32_TRACE`.
   - Java discovery through a seeded virtual registry (`reg_seed_windows_java()` in platform/win32_registry.inc).
   - platform/win32_missing_exports(.inc/_table.inc) stubs + loader.c exports (GetDynamicTimeZoneInformation,
     GetFriendlyIfIndex, GetIfTable, ToAscii/ToAsciiEx, ...) needed by the JVM/awt/net DLLs.
   - Token APIs (platform/win32_advapi_misc.inc): OpenThreadToken, ImpersonateSelf, RevertToSelf, SetThreadToken
     succeed. Before, `Files.isWritable/isReadable` were false => TLauncher created `.minecraftNNN` fallback dirs.
   - SEH on worker threads: `beer_dispatch_stack_bounds()` (RaiseException dispatch + RtlUnwind accept the thread's
     own stack), and RtlUnwind continues at the exception context when the walk reaches host (loader) code after a
     directly-called handler (`host_bounce`). C++ exceptions (awt `std::bad_alloc`) are now caught; the JVM no longer dies.
     `BEER_EXCEPTION_DIAGNOSTICS=1` also prints `[SEH] throw type:` (MSVC ThrowInfo -> type_info name).
   - Cross-thread SendMessage (loader.c, before impl_PeekMessageW): `SentMessage` queue, `g_pump_threads[64]`,
     `process_sent_messages()`, `thread_is_pumping()`, `send_message_to_thread()` (3 s fallback to inline). SendMessageW
     to a window owned by another pumping thread now runs the WndProc on the owner thread (AWT needs this: running the
     toolkit WndProc on the sender thread used the toolkit's JNIEnv => IllegalMonitorStateException => FindClass NULL
     => `std::bad_alloc`). The AWT toolkit thread sits in WaitMessage, not Peek/GetMessage, so `impl_WaitMessage` and
     `impl_MsgWaitForMultipleObjects` now call `process_sent_messages()` every iteration. `BEER_SENDMSG_DIAGNOSTICS=1`
     prints `[SENDMSG] hwnd msg from owner pumping`. Verified `owner=38 pumping=1`; this fixed thread ownership
     but did NOT by itself eliminate IllegalMonitorStateException (see stack finding below).
   FOLLOW-UP 2026-11-18 — generic contracts only; no EXE/JRE patching or executable-name branches:
   - Identified the hidden exception behind awt.dll's `std::bad_alloc` at RVA 0xA953F. Read-only JVM metadata and a
     pending-exception watchpoint showed `java/lang/IllegalMonitorStateException` from objectMonitor.cpp:1820.
     Even on the right toolkit thread, Beer called the guest WndProc on its private API host stack. HotSpot's
     lightweight monitor ownership checks compare stack lock addresses against its recorded Windows thread stack.
     `call_window_callback6()` now restores guest stack/TEB bounds across USER32 callbacks and reserves separate
     host-stack space for reentrant imports; shared by window dispatch and CallWindowProc, not Java-specific.
   - Implemented real COMCTL32 Set/Get/RemoveWindowSubclass and DefSubclassProc in platform/win32_subclass.inc,
     including ordinals 410..413, pointer-width ref/id/results, owner checks, self-removal, nested continuations and
     WM_NCDESTROY cleanup. Added generator ordinal coverage, not just one hand-edited lookup.
   - Independent Java8 FrameProbe creates/shows/disposes an AWT Frame and exits 0 (~0.76 s, 124 MiB peak).
     `/tmp/beer-frame-subclass.log`. Actual TLauncher also gets past the old component-peer failure.
   - Next blocker was generic legacy Winsock DNS: impl_gethostbyname rejected every non-numeric name although host
     DNS worked. It now resolves through host getaddrinfo and copies IPv4 results into a Windows-layout thread-local
     hostent (never exposes libc's incompatible layout). Tests cover multiple copied addresses/canonical name,
     localhost, numeric input, and error state. This is the Windows x64 path used by the JVM; do not assume PE32
     pointer-bearing DNS/subclass APIs are covered without auditing their WoW32 wrappers.
   - Real TLauncher then downloaded its libraries and ~83 MB runtime, started bundled Windows Java 1.8.0_281, and
     reached JavaFX/Glass initialization. `/tmp/beer-tlauncher-dns.log` (100 s bounded run, 655 MiB peak).
     Its next confirmed fatal was WINMM delay-load export timeSetEvent, not an OpenGL/gameplay failure.
   - Added real timeSetEvent/timeKillEvent in platform/win32_mm_timer.inc: one Windows-prepared worker, monotonic
     one-shot/periodic deadlines, function/event-set/event-pulse callbacks, full-width user data, self-cancellation,
     and synchronous cancellation draining. Guest function entry enables Windows syscall interception; nonexistent
     timer IDs return MMSYSERR_INVALPARAM. Named WINMM exports published. No fake success stub.
   - Validation: make + make test-native-loader + full make test-input PASS; editor diagnostics clean. Real-loader
     tests include guest-stack callback bounds + reentrant import, subclass removal/destruction and name/ordinal
     lookup, DNS layout/copies, multimedia callback ABI/TEB bounds and cancellation. Build retains existing unrelated
     truncation warnings. RE8 and RE9 each completed separate 75 s / 6 GiB gates, reached Vulkan swapchains and had
     no logged crash/device loss (`/tmp/beer-re8-java-regression.log`, `/tmp/beer-re9-java-regression.log`).
   STATE AT PAUSE / NEXT:
   - Independent JavaFX probe with controls fails default-font loading (PrismFontLoader.loadFont NPE); removing
     the Scene/font dependency opens a JavaFX window, gets past timeSetEvent, but its 2 s PauseTransition never
     fires within the 35 s bounded run. Thus multimedia API contracts pass, but JavaFX pulse/message delivery is
     NOT proven working. Logs `/tmp/beer-fx-probe.log`, `/tmp/beer-fx-timer-probe.log`; probe sources/classes in
     `/tmp/beer-java-probe`. Trace actual timer callback -> Glass PostMessage/dispatch before guessing a fix.
   - Last actual launcher runs (`/tmp/beer-tlauncher-mm-final.log`, `/tmp/beer-tlauncher-mm-retry.log`, each 100 s)
     stop in Bootstrapper.fixedOnce, then Swing OptionPane Icon ClassCastException. The chosen downloaded
     jre1.8.0_281/bin/javaw.exe is now absent: the launcher's recovery removed it after the earlier JVM failure.
     The retries did not start a bundled-JVM child. Investigate validation/re-extraction/process-start recovery
     instead of treating these runs as proof the bundled runtime works with timers.
   - Review remaining generic callback syscall-selector transitions and prepared-worker DLL notification
     serialization before claiming complete callback ABI coverage; existing non-window callbacks remain unaudited.
     No negative-control stack run or optimized/sanitized full-loader validation was completed this session.
   - Minecraft itself has NOT launched; no gameplay or full 32-bit API coverage claim. All bounded services stopped.
   Known non-fatal: cmd.exe CreateProcess error=2, "Attempt to allocate stack guard pages failed", missing exports
   `GetFinalPathNameByHandleW`, `FindFirstStreamW`, `FindNextStreamW`, `SetThreadDpiAwarenessContext`,
   `GetHandleInformation` stub, d3d9/opengl32 absent (Java2D falls back), Swing OptionPane icons need
   `Win32ShellFolder2` natives (LoadIcon/GetIconInfo/GetDIBits). Minecraft itself needs far more AWT/GDI/GL support.
   Tools: Java test harness `/tmp/jt/T.java` (`javac --release 8`; run the JRE `java.exe` under the loader with
   `--cmdline="\"Z:\\...\\java.exe\" -cp Z:\\tmp\\jt T"`, exe path must be quoted); `kill -USR1 <javaw pid>` dumps
   `[STACKS] wtid=... api=...` wait states into the log; TLauncher classes extracted to /tmp/tlj.

   RESUMED 2026-11-23 (TLauncher active; installer remains paused):
   - Runtime validation only checks the jre1.8.0_281 directory, not javaw.exe. Both runtime/temp trees
     were empty. Preserved them as timestamped .incomplete backups; genuine runtime redownload succeeded
     in /tmp/beer-tlauncher-recover.log (160 s whole-cgroup cap). Bundled 8u281 child starts; failure cleanup
     removes its files again. Check actual files before retrying; do not repeatedly trust directory presence.
   - Confirmed JavaFX dwrite.dll factory lookup returns NULL for DWriteCreateFactory. DWFactory initialization
     fails, followed by WebPage.twkInit native NULL write at elapsed 3.395 s (hs_err_pid319559.log in the original
     .minecraft directory). No DirectWrite implementation or dummy COM object added.
   - Upstream OpenJDK ShellFolder2.cpp confirms standard-view icons use a toolbar TB_LOADIMAGES /
     TB_GETIMAGELIST -> ImageList_GetIcon -> GetIconInfo -> GetDIBits. Earlier GetIconInfo-only diagnosis was
     incomplete; toolbar/image-list/icon ownership are still missing. No fake bitmap handles/draw success added.
   - Added real GetDIBits prerequisite over existing GDI objects: 24/32-bit RGB readback, header format query,
     top-down/bottom-up output, partial/clamped rows, deterministic padding and rejected unsupported formats.
     Removed earlier zero stub shadowing the export. Tests exercise actual ABI dispatch, source/output depths
     and orientations, row bounds, output canaries and invalid/stale handles. Build + full make test-input
     (including native-loader) PASS; editor diagnostics and diff-check clean. No post-change launcher run:
     this prerequisite alone cannot unblock missing toolbar/icons/DirectWrite. No game regression run while
     another workflow owns RE9. JavaFX pulses and Minecraft gameplay remain unproven.

   CONTINUED 2026-11-24:
   - Replaced CreateIconIndirect/GetIconInfo/DestroyIcon zero stubs with real GDI-backed icon ownership.
     Win64 ICONINFO inputs are copied; color and one-bit AND/XOR mask planes have independent storage.
     GetIconInfo allocates caller-owned bitmap copies, including rollback on allocation failure; DestroyIcon
     releases only icon objects. DeleteObject/GetObjectType do not misidentify icons as ordinary GDI objects.
     CreateBitmap now supports actual 1/24/32-bit storage and WORD-aligned input rows. Monochrome mask
     readback expands to RGB black/white without fabricated alpha; indexed format queries remain unsupported.
   - Tests cover real export dispatch, output structure canaries, source/output lifetime independence,
     mask pixels and color alpha, monochrome cursor hotspots, stale/wrong handles and invalid input.
     Independent external Windows 8u411 AWT probe sets an ARGB frame icon, shows/disposes its own window
     and exits 0 (/tmp/beer-tl-icon-probe.log, service runtime 1.151 s). This is only an AWT lifecycle smoke
     test, not proof Swing toolbar extraction or JavaFX works. No automated guest clicks/keys.
   - Full build/native-loader/input tests pass. No launcher retry or game gate this increment; concurrent
     Onimusha workflow left untouched. Remaining: real toolbar built-in image-list loading/extraction,
     system LoadIcon resources and DirectWrite font factory. DWrite.dll DOES exist on the Windows volume
     (capital D/W); the previous lowercase-only ls missed it. Loading it is not yet a proven compatible path.

   - Toolbar follow-up: ToolbarWindow32 handles TB_LOADIMAGES(IDB_VIEW_SMALL_COLOR, HINST_COMMCTRL)
     and TB_GETIMAGELIST(0). Built-in list has 13 original 16x16 glyphs with transparent masks; extracted
     icons are independently owned. Repeated loads, explicit destroy and window cleanup are covered by
     native contracts. No general toolbar rendering or custom image-list support is implied.
   - Windows 8u411 probe exercised the exact Swing getStandardViewButton route: all 12 Java-cache
     entries were nonblank, distinct and partly transparent (/tmp/beer-toolbar-probe.log). Build and
     full test-input passed (/tmp/beer-toolbar-input.log). Actual 160 s bounded TLauncher retry
     (/tmp/beer-toolbar-live.log) redownloaded 8u281, no longer threw the standard-view bitmap NPE,
     and reached LOADING_WINDOW. It still logged a separate standard FileExplorer warning, then failed
     in JavaFX/WebKit after missing DWriteCreateFactory. The bootstrapper's fallback OptionPane still
     threw an Icon ClassCastException. No usable launcher, JavaFX pulse proof or Minecraft gameplay yet.

   - DirectWrite follow-up: a standalone JavaFX font-enumeration probe explicitly loaded the genuine
     Windows DLL through Beer's ordinary PE loader, and process attach succeeded. The initial probe
     reached the missing GetSystemWindowsDirectoryW API. Added shared ANSI/Unicode exports through
     Kernel32/KernelBase using the prefix's single Windows directory; tested buffer-size and output
     behavior. Build and full input tests passed. The repeat probe advanced to CreateWellKnownSid
     (type 23, null output buffer to query its size); the DLL expected ERROR_INSUFFICIENT_BUFFER
     and entered fail-fast when the unimplemented call did not supply it. Font enumeration and
     launcher startup are not fixed. No loader rule, guest DLL patch, or failure bypass was added.

   - SID follow-up: implemented fixed well-known Win32 identities with real SID bytes, size query,
     insufficient-buffer and invalid-input behavior. No token membership or permissions changed;
     domain-relative and logon-session SID construction remains unsupported. Build and full input
     regression suite pass. Genuine DirectWrite now gets past the prior SID failure, attempts ALPC,
     and then calls the missing ResolveDelayLoadedAPI for a service-management API set. The call
     returns null and the guest faults at RIP 0; the service's exit status 0 reflects the loader's
     existing emergency fault path, not successful font enumeration (/tmp/beer-dwrite-sid.log).
     Next: general PE delay-import resolution, then verify the actual service API behavior.

   - Delay-load follow-up: shared Win64 ResolveDelayLoadedAPI supports RVA-based descriptors with writable
     IAT/module slots and named or ordinal imports via the existing loader. It checks image bounds,
     page permissions and name-table termination before updating the slot; failed lookups do not
     overwrite the IAT. Failure hooks and read-only IAT updates are not implemented. Build and full
     input suite passed, including real delayed name lookup and rejection contracts. Genuine DirectWrite
     now invokes the resolver and reaches the downstream OpenSCManagerW export lookup, which fails
     (/tmp/beer-dwrite-delay.log). No font enumeration, service emulation, or launcher workaround added.

   - Service-manager follow-up: route the service-management API set to Beer's Advapi32 implementation.
     The prefix has an empty local service database: connection handles support connect/enumerate,
     absent services fail with ERROR_SERVICE_DOES_NOT_EXIST, and remote or mutating access fails.
     No host service access, manufactured font-cache service, or program-specific branch. Build and
     full input suite pass, including API-set lookup, access and stale-handle checks. The real
     DirectWrite probe gets past the delayed service lookups, then faults after the unimplemented
     AlpcInitializeMessageAttribute/AlpcGetMessageAttribute calls (/tmp/beer-dwrite-scm.log).
     NtAlpcConnectPort also remains unimplemented. Font enumeration and launcher startup are not fixed.

   - ALPC attribute follow-up: real Win64 header size, initialization and allocated-record lookup
     based on the installed Windows ABI. Covers short-buffer queries, sparse/dense combinations and
     untouched payloads; build and full test-input passed. No ALPC transport emulation; NtAlpcConnectPort
     remains unimplemented. Genuine Windows DirectWrite enumerated seven families both with an explicit
     DLL path and via ordinary Beer DLL discovery (/tmp/beer-dwrite-alpc.log, /tmp/beer-dwrite-discovery.log).
   - Bounded real TLauncher retry used existing BEER_DLL_PATH pointed at an isolated temporary directory
     containing only a symlink to the genuine user-owned DirectWrite DLL, plus the ordinary runtime path.
     No guest binary mods, loader special case, or global/persistent DLL install. Bundled Java loaded
     DirectWrite naturally and advanced to PREPARING_MAINPANE with no previous font factory error or
     WebKit access violation logged. Still there when the service reached its 160 s cap
     (/tmp/beer-tl-dwrite-live.log). Diagnose MainPane startup waits and verify JavaFX pulse delivery
     independently before changing timer or message code. No usable launcher or Minecraft yet.
   - The standalone JavaFX stage probe reproduced the stall. Glass posted its callback and GetMessage
     retrieved it on the correct thread, but GetPropW rejected the helper HWND after a second window
     took the native surface. Properties now belong to live HWNDs and are reclaimed on destruction.
     Native regression covers independent keys, dispatch after surface reassignment, and table reuse.
     Build and full test-input passed. With the bundled Windows JRE, Platform.runLater, ten consecutive
     pulses, and the two-second PauseTransition all completed (/tmp/beer-fx-pulse-properties.log).
   - A separate local WebView probe reached SUCCEEDED, then crashed in the WebKit timer's native stack
     scan at jfxwebkit RVA 0x11d5820. The same fault occurred with genuine Direct2D supplied alongside
     DirectWrite, and in the original launcher after PREPARING_MAINPANE (/tmp/beer-fx-web-d2d.log,
     /tmp/beer-tl-properties.log). The launcher JVM reported a read above its JavaFX thread's stack.
    Exact-runtime retry reproduced the fault (/tmp/beer-tl-stacktrace.log). The opt-in stack-query
    trace showed the JVM's own queries on the JavaFX thread ending at the correct stack base; it did
    not capture a WebKit query on that thread's guest stack. External Java 8u411 did query its guest
    stack from WebKit, but aborted earlier and is not an equivalent repro. Trace how 8u281 obtains
     and caches its scan bounds before changing stack or guard-page behavior.
   - Exact 8u281 stack tracing identified two generic faults: InitOnceExecuteOnce ran its callback
     on Beer's private host stack (WebKit cached that range), and raw worker-stack mappings lacked
     a unified Win32 allocation base. Synchronous InitOnce now uses the reentrant guest-stack
     bridge. Guest worker stacks have tracked reservations and retain fixed hard overflow protection;
     stack growth is not implemented. Native regressions cover both contracts. A local WebView ran
     through page load, ten pulses and the two-second transition without the access violation.
   - A 100 s real retry with genuine DirectWrite and Direct2D in the ordinary DLL search path
     loaded the launcher page, then BrowserPanel.loadSucceeded logged a JSException; no previous
     stack-scan access violation, no usable launcher (/tmp/beer-tl-initonce.log). A local DOM and
     arithmetic expression reproduced the JSException, ruling out a dependency on the launcher
    page itself (/tmp/beer-fx-localscript.log). JavaScriptCore reported useJIT=false in an isolated
    diagnostic rerun and still threw the same exception (/tmp/beer-fx-jsc-interpreter.log).
    Separately, JavaFX text rendering still fails at
     CreateWicBitmapRenderTarget; Beer's WIC factory lacks writable bitmap creation. Do not use a
     launcher-specific bypass for either issue. Minecraft has not launched.
   - 2026-11-27: corrected worker-stack region order to reserved space, committed hard
     NOACCESS overflow page, then writable stack, all under one allocation base. The hard
     page now directly borders the writable interval. Protection remains fixed; this is not
     PAGE_GUARD or demand stack growth. Updated native stack-layout regression; build,
     test-input (including native ABI and SEH tests), and diff-check passed.
   - Exact bundled 8u281 independent local WebView probe reproduced the blank JSException
     before this change (/tmp/beer-fx-current-baseline.log), then evaluated 42, 6*7, a string,
     and document.body.textContent successfully (/tmp/beer-fx-current-layout.log). Expanded
     tests passed 200 depth-100 recursive evaluations and propagated an intentional Error
     with its message intact. Two reruns completed a 30-second post-evaluation interval
     (/tmp/beer-fx-current-vmtrace.log, /tmp/beer-fx-current-vmretry.log), but an earlier
     expanded run aborted during that interval (/tmp/beer-fx-current-soak.log).
   - Original launcher retries (120 s and 100 s whole-cgroup caps, 6 GiB memory cap) loaded
     the page and reached "finished listens into server_choose" without the previous
     JSException. The JVM subsequently exited 3: exact WebKit disassembly at RVA 0x16f48b9
     calls abort after VirtualFree(MEM_DECOMMIT) fails. Opt-in BEER_VM_FREE_DIAGNOSTICS
     captured a 16 KiB decommit failure in both local and launcher tests. Native errno in
     this wrapper is only a snapshot and can be stale on validation failure; no syscall
     cause or stack-overflow cause is established. The straced local rerun did not reproduce
     the failure. Logs: /tmp/beer-tl-layout.log and /tmp/beer-tl-vmretry.log. Next: trace
     reservation ownership of the failed address and distinguish lookup/range failure from
     mprotect failure. WIC-backed glyph rendering remains separately incomplete. No
     launcher/JVM binary changes, fabricated success, usable-launcher or Minecraft claim.
   - 2026-11-28: VirtualFree's native implementation now sets deterministic EINVAL on
     ownership/range/argument failures and preserves the real mprotect errno. Optional
     decommit-range logging captures the allocation base and size while holding the
     registry lock; the wrapper's errno snapshot is no longer stale for these failures.
     Also implemented the documented zero-size MEM_DECOMMIT contract at the exact
     allocation base: decommit all pages but retain reservation ownership. Native tests
     cover whole-reservation decommit, rejected interior zero-size requests, overflow,
     crossing allocation bounds, already-reserved pages, zero-filled recommit, and an
     intentionally missing host page (ENOMEM distinguished from EINVAL). Build, full
     test-input/native ABI/SEH suite, editor diagnostics, and diff-check passed.
   - Today's 100 s and 160 s original-launcher retries reached browser listeners without
     reproducing the prior decommit abort; both ended at their whole-cgroup time caps.
     Three 30-second local script soak probes passed, as did two expanded probes creating
     2.5 million temporary JavaScript objects followed by a 30-second interval. Logs:
     /tmp/beer-tl-decommit.log, /tmp/beer-tl-decommit-long.log, /tmp/beer-fx-decommit-1.log
     through -3.log, /tmp/beer-fx-heap.log and /tmp/beer-fx-heap-fast.log. These retries
     preceded the zero-size contract change. The known WebKit failure uses a nonzero
     16 KiB size, so the zero-size fix does NOT establish its resolution. No replacement
     failure cause captured yet; retain the intermittent failure as unresolved. WIC
     writable bitmap/rendering implementation remains pending; Minecraft not launched.
   - 2026-11-28 WIC increment: implemented IWICImagingFactory::CreateBitmap (slot 17)
     for 32bpp BGR/BGRA/PBGRA with actual zero-initialized owned pixel storage, source
     readback and resolution metadata. IWICBitmap::Lock and IWICBitmapLock expose actual
     rectangle pixels, parent stride, bounded data span, format and size. Locks retain
     the bitmap; readers share, writers exclude both other locks and CopyPixels.
     Unsupported formats/palettes/converter inputs still fail; no fabricated render target.
   - Direct WIC COM methods now compile with local SSE2 options so GCC preserves Win64
     XMM6-XMM15 across SysV libc calls (verified in generated Lock prologue); loader
     compilation options outside this include are restored. Vtable publication uses
     pthread_once. New tests/wic_bitmap_contract.inc exercises actual guest COM slots,
     format/readback, nonzero subrect offsets, premultiplied-byte preservation, lock
     exclusion, reference lifetime, DPI, invalid/overflow inputs, and existing BMP
     decoder/converter behavior. Final build, full input/native ABI/SEH suite, editor
     diagnostics and diff-check passed (/tmp/beer-wic-final2-input.log).
   - Independent exact-8u281 WicRenderProbe creates and locks a real 16x12 PBGRA bitmap
     (768 bytes, stride 64). Genuine Direct2D still returns a null render target for both
     default and software options; the JNI wrapper hides its failure HRESULT. Logs:
     /tmp/beer-wic-render.log. Local WebView script/allocation/30-second soak still passed,
     but text now reports STRIDE * HEIGHT exceeds length of data downstream in Pisces
     (/tmp/beer-fx-wictrace.log); no WIC lock was requested by that glyph path, so do not
     infer an undersized lock buffer from this message. Direct2D creation/GPU dependency
     diagnosis remains next, not fabricated bitmap pixels or suppressed rendering errors.
   - Original launcher 120 s / 6 GiB capped retry loaded the page and completed browser
     listeners without a captured decommit abort (/tmp/beer-tl-wic.log); ended at the time
     cap. Neither a usable launcher, complete text rendering nor Minecraft is established.
   - 2026-11-28 Direct2D diagnosis: a bounded debugger probe inspected the real JavaFX
     JNI wrapper after genuine CreateWicBitmapRenderTarget. Both default and software
     options return 0x8899000b (D2DERR_NO_HARDWARE_DEVICE). BD11 refuses IID
     a05c8c37-d2c6-4732-b3a0-9ce0b0dc9ae6, which public headers identify as
     ID3D11Device3, NOT ID3D11Multithread. Actual multithread IID is
     9b7e4e00-342c-4106-a19f-4f2704f689f0. Logs: /tmp/beer-d2d-wicbreak.log.
     Genuine D2D factory creation already works; missing Beer CoCreateInstance D2D
     routing is not the cause. Next inspect Device3 dependency and real supported
     fallback behavior; do not expose a Device3 GUID with a base/wrong vtable.
   - A generic BD11 ID3D11Multithread implementation was added: owned tear-offs,
     proper IUnknown identity/refcounts, previous-state SetMultithreadProtected BOOL,
     recursive Enter/Leave on the device mutex, and enabled immediate-context scoped
     guards using that same lock (typed float entry points retained). Defaults off;
     deferred contexts reject it. Context and initialization cleanup improved.
     Initial diagnosis incorrectly supplied the Device3 GUID to this implementation;
     corrected before final validation and added a negative Device3 QI regression with
     an initialized immediate context. The transient wrong-vtable probe result is NOT
     rendering progress. Final genuine probe again refuses Device3 and returns the
     hardware-device error; no application-specific success/bypass retained.
   - make test-d3d11-multithread verifies real Win64 slots, identity, lifetime, toggle,
     recursion, cross-thread blocking and automatic-context exclusion without sleeps;
     final build, this regression, full test-input/native ABI/SEH, diagnostics and
     diff-check passed (/tmp/beer-mt-final-test.log, /tmp/beer-mt-final-input.log).
     Device lifetime retains the existing process-owned policy; toggling protection
     while other calls are unprotected requires caller synchronization. Text/launcher/
     Minecraft remain incomplete; this contract addition does not resolve Device3.
   - 2026-11-28 creation configuration: BD11 now caches by exact flags and granted
     feature level, configured before publication; later calls cannot mutate an earlier
     device. Both loader creation wrappers fix optional-output and swap-failure reference
     ownership. Accepted flags: 0, SINGLETHREADED (1), BGRA_SUPPORT (0x20), or 0x21.
     DEBUG returns SDK_COMPONENT_MISSING; other bits return E_INVALIDARG. This tightens
     previously ignored flags and retains more process-owned GPU memory per configuration.
     Driver/adapter/software selection, legacy path and feature-level policy are unchanged.
     CPU-only make test-d3d11-creation, multithread, full test-input, build, diagnostics
     and diff-check pass (/tmp/beer-config-test.log, /tmp/beer-config-mt.log,
     /tmp/beer-config-input.log). Existing test-d3d11 still has unrelated link failures.
   - Two genuine Direct2D retries confirm WIC storage/lock success, but no render target.
     Debugger capture at D2D caller RVA 0x6335e observes flags 0x21 and level 0xb000,
     then refused Device3 and HRESULT 0x8899000b for default/software options
     (/tmp/beer-d2d-config-inspect.log). Read-only DLL analysis establishes mandatory
     Device3 then Context3 queries with no older-interface fallback; further contracts
     include context-state swapping, extended rasterizer/SRV methods and DXGI Device2/3.
     These interfaces remain unexposed until their typed ABI and semantics are implemented.
     No rendered pixels/glyphs, usable launcher or Minecraft success is established.
   - 2026-11-28 state foundation: owned pipeline capture/copy/reset/dispose retains
     each binding (including aliases), but not borrowed SRV-resource pointers. Fixed
     existing ExecuteCommandList(TRUE): start replay from defaults, restore the caller's
     owned snapshot afterward and invalidate all backend binding shadows; FALSE ends
     at defaults. Internal mutable banks save outgoing state and restore incoming state,
     retain default/active/previous owners, reject foreign devices/deferred contexts and
     allocate before mutation. NULL swap has no effect. No COM factory/interface is
     exposed: stream output, class instances, lower-feature/interface emulation and
     backend constant-buffer ranges remain incomplete. Details: docs/bd11-context-state.md.
     Public-header audit confirms 77db970f is IDXGIDevice1, NOT ID3D11Device1; actual
     Device1 IID is a04bfb29-08ef-43d6-a49c-a9bdbdcbe686. Negative QI regressions cover
     Device1/2/3 and Context1/2/3. Build, state/multithread/creation tests, full input,
     editor diagnostics and diff-check pass (/tmp/beer-state-main-*.log); CPU state and
     multithread fixtures additionally pass O0/O2/ASan+UBSan with leak checks.
     Genuine 8u281/WIC/Direct2D retry still refuses Device3 with flags21/levelb000 and
     HRESULT8899000b (/tmp/beer-d2d-state.log). This fixes a reusable existing contract,
     not text rendering or launcher readiness. No guest binaries or loader shortcuts changed.
   - 2026-11-28 extended object prerequisites: typed internal RasterizerState1 and SRV1
     creation paths, complete 9/10-slot child ABI tables, verified GUIDs and exact
     40/44-byte raster and 24/28-byte SRV getters. Fixed legacy SRV GetDesc's 32-byte
     overwrite of a 24-byte Windows structure. New objects retain device/resource owners;
     private-data methods truthfully return E_NOTIMPL, not legacy no-op success.
     Unforced raster state and compatible typed single-color-plane SRVs use existing
     backend paths. Nonzero forced samples, MS/line-AA raster modes, planar/depth/stencil
     extended SRVs, nonzero planes and raw/structured extended buffers remain unsupported.
     Dimension/format/ownership/bind/range validation precedes allocation; invalid ranges
     are not clamped into success. Device/context tables remain 43/115 and extended
     creation is NOT installed in them. Details: docs/bd11-extended-objects.md.
     Main all-source O2/O0/ASan+UBSan leak tests pass, including typed private-data failures,
     guard-page descriptors/getter canaries, actual base SRV regression and rollback.
     Build, state/multithread/creation/full input, editor and diff checks also pass
     (/tmp/beer-ext-main-*.log). Genuine Direct2D retry remains at Device3 refusal and
     HRESULT8899000b default/software (/tmp/beer-d2d-ext.log); no rendering success.
   - 2026-11-28 real private data: existing D3D11 device slots34..36 and all child,
     context/command-list slots4..6 now use typed GUID-keyed copied storage and actual
     foreign IUnknown AddRef/Release, replacing no-op success and extended-child NOTIMPL.
     Missing/undersized gets return NOT_FOUND/MORE_DATA with required size and no writes;
     size queries do not AddRef. Getters pin entries across unlocked COM callbacks;
     replacement is failure-atomic, removal/destruction releases outside the store mutex.
     Final Release tombstones and detaches storage before callbacks/destruction. Tests cover
     full keys/object isolation, blobs versus interfaces, empty versus absent keys, NULL
     interface values, failure rollback, reentrant callbacks, concurrent replacement/getters
     and final cleanup. Ordinary self-reference cycles remain caller responsibility.
     DXGI forwarding ownership is still unsafe to share and is deliberately not wired.
     Details: docs/bd11-private-data.md. Main O2/O0/ASan+UBSan leak tests, build,
     extended/state/multithread/creation/full input, editor and diff checks pass
     (/tmp/beer-private-main-*.log). No loader, VM or BD12 source edits by this task.
     Genuine D2D probe still refuses Device3 at6335e with flags21/levelb000 and returns
     HRESULT8899000b (/tmp/beer-d2d-private.log); this is not a rendering fix.

   - 2026-11-28 (later) DIRECT2D ROOT CAUSE: JavaFX 8u281 DWGlyph.getPixelData draws every GRAYSCALE glyph through
     getD2DMask (Direct2D WIC render target); only LCD glyphs use DirectWrite's ClearType alpha texture alone (plain
     Labels rendered: probe TextProbe, 917 dark px). WebKit text is grayscale -> always Direct2D. Genuine d2d1.dll's
     device setup (d2d1+0x57b45..) QIs the D3D11 device for IDXGIDevice2 and then the PRIVATE, undocumented
     26c5dc23-e49c-4b0a-8f79-e7b1ac804d32 (defined only in d3d11.dll; dcomp uses it too; RenderDoc blocks it as
     "internal unsupported"), and fails hard without it. So genuine Direct2D cannot run on BD11.
     Probe tooling (scratchpad fxprobe: TextProbe/WebProbe + run.sh, bundled 8u281 + genuine DWrite/D2D via
     BEER_DLL_PATH): BEER_BD11_PROBE_EXTENDED=1 gives devices/contexts Device3 (65) / Context3 (147) tables, new slots
     log "[BD11 PROBE] ... slot N" and fail; QI hands out Device1-3/Context1-3 only in that mode.
     Implemented on the way (probe mode only for the Device1/Context1 slots): ID3DDeviceContextState COM object over
     the existing banks, Device1::CreateDeviceContextState (slot 47: exact device level, D3D11 emulated interfaces
     only) and Context1::SwapDeviceContextState (slot 131) - bd11_context_state.c. IDXGIDevice2/3 (Offer/Reclaim/
     EnqueueSetEvent/Trim, bd11_swap.c) are exposed by default.
     NEXT (proposed): Beer's own minimal d2d1 for what JavaFX's DirectWrite glyph code uses: D2D1CreateFactory,
     ID2D1Factory::CreateWicBitmapRenderTarget over Beer's WIC bitmap, render target BeginDraw/Clear/SetTransform/
     SetTextAntialiasMode/CreateSolidColorBrush/DrawGlyphRun (grayscale coverage from the guest DWrite glyph-run
     analysis)/EndDraw. Genuine d2d1.dll must then not be preferred over it.
   - 2026-11-28 (evening) TLAUNCHER WORKS (user: "works now!", "now great"). Beer's own d2d1
     (platform/win32_d2d1.inc) draws WebKit text. Launch used: capped scope + `BEER_DLL_PATH=<fxprobe>/dlls` (only
     DWrite.dll), log /mnt/hdd2/beer-trace/tlauncher-host10-20261128.log. Fixes, in the order hit:
     1. WebKit abort(): VirtualFree(MEM_DECOMMIT) on C-heap pages Beer never VirtualAlloc'd -> EINVAL. Now private,
        writable, non-image host memory decommits as MADV_DONTNEED; commit-only VirtualAlloc there returns the address
        (host_owned_writable_range, win32_virtual_memory.c).
     2. Black AWT/Swing windows:
        - GetDCEx was a stub returning 0, and GetUpdateRgn/ValidateRgn/GetRegionData were stubs, so AWT's WmPaint
          dropped every paint. Implemented.
        - The missing-exports table is the FIRST include in g_impls and shadowed real impls (memory
          stub-table-shadows-impls). It also hid 16 real GDI functions: origins, clip rects, MoveToEx/LineTo.
          Repointed.
        - SelectClipRgn and ScrollDC (Java2D copyArea) implemented.
        - GetDC/GetDCEx reset the reused DC (origins, clip): Java offsets each DC by the frame insets.
     3. Java2D keeps DCs without ReleaseDC: per-DC "drawn" flag (beer_gdi_dc_take_drawn). PeekMessage, GetMessage and
        WaitMessage (4 ms wakes) present drawn "other" windows and flush the native window (was ~5 fps).
        Dialogs owned by AWT's hidden frame stay surfaceless "other" windows. An owned+WS_CAPTION native-window
        experiment was reverted.
     4. WM_MOUSEWHEEL/HWHEEL lParam on the native window is now SCREEN coordinates (AWT ScreenToClient; scroll was
        ignored).
     5. TranslateMessage WM_CHAR: added US-layout OEM punctuation, Shift+digit symbols and the numpad (no "_" before).
        Layout-aware chars (XLookupString) are not done.
     Copied from the Windows .minecraft into the prefix (user asked: only the Iris version): versions/
     iris-fabric-loader-0.18.2-1.21.11 (standalone json, asset index 29, java-runtime-delta), its 83 libraries,
     index-29 assets, assets/log_configs, runtime/ (3 JREs) and shaderpacks/. The Windows mods/ folder is empty.
     NEXT (user, "next opengl support"): Minecraft itself needs OpenGL (opengl32.dll/WGL via LWJGL) under Beer. Not
     started; the game launch has not been tried yet. Still open: the TLauncher NPE in TlauncherUtil.isAdmin (harmless
     so far) and BEER_PAINT_DIAGNOSTICS (GetDCEx/GetUpdateRgn logs, left in).

Others not to forget:
- RE9: run ended with ExitProcess(-1) at re9.exe+0x9ea20ce (ask whether user-initiated); exit crash after
  Streamline shutdown (NULL read re9.exe+0x5bc1987); startup Xid 31 @0x04fa1000; camera stutter.
- RE8 RT perf gap (~800 tiny dispatches/frame); FSR FG.
- Review the dxil-spirv QueueFamily coherence change (kept, did not fix anything; revert if perf drops).
- Other games per memory: PRAGMATA stutter while moving, Onimusha, WWM (press Start), Stellar Blade low fps,
  RE4 capped at 1080p, Beast of Reincarnation visuals unverified, Android RE8 (paused).
- Run RE8 gate + RE9 after any default change; commit only when the user asks.
- **DXR / mesh / VRS default-on (2026-11-13, user request):** `BEER_DXR`, `BEER_BD12_MESH`, `BEER_BD12_VRS` are now on
  where the device has the extensions (`=0` hides each; manager switches are now opt-outs). Smoke (100 s each):
  RE8 OK (first launch once: device lost, Xid 69 + 32 at the title, `RayTracing=false` @1.3x; two re-runs clean,
  unexplained), RE9 OK, PRAGMATA OK, Onimusha OK 120 fps, RE4 OK ~52 fps, Beast OK 60, WWM OK 60.
  **Stellar Blade REGRESSION:** "LowLevelFatalError ... RayTracingDevice->CreateStateObject failed
  (D3D12RayTracing.cpp:359)". Log: `[BD12 RT] local root signature with 3 parameters is not supported yet`, then
  `[DXR] CreateStateObject FAILED (#1): libraries=0 hit_groups=0 subobjects=8` => DXR is incomplete: no local root
  signatures (shader-record arguments), and state objects without a DXIL library (collections / config-only) fail.
  GoT smoke invalid (launched EOSAuthLauncher.exe, 32-bit; use GhostOfTsushima.exe).
  Config backups before the smoke: /mnt/hdd2/beer-backup/dxrdefault-0240/.

**DONE 2026-11-12 03:20: real sampler feedback (tier 0.9). RE8 RT renders correctly with NO fake env** (user
confirmed; launch with `BEER_DXR=1 BEER_BD12_VRS=1 BEER_BD12_MESH=1` only). Implementation:
VK_EXT_shader_image_atomic_int64 (modern->image_int64_atomics); OPTIONS7 SamplerFeedbackTier=90 when available;
FEATURE_LEVELS 12_2 only when DXR(offered)+VRS2+mesh1+SF0.9+SM6.5 are all real; feedback maps (DXGI 189/190 via DESC1
entry points, region read at DESC1+52 through `t_desc1`) = R64_UINT storage images, padded extent (region grid rounded
to 16, low 4 bits = log2 region, dxil-spirv convention), 1 mip; CreateSamplerFeedbackUnorderedAccessView = R64
storage-image view; translator maps FEEDBACK_TEXTURE_2D(_ARRAY); ClearUAV zeroes; ResolveSubresourceRegion
(List1 slot 64, was a no-op) modes 4/5 via bd12_feedback.c: copy map/R8 to scratch, BDA compute
(graphics/d3d12v/shaders/sampler_feedback.comp -> bd12_sampler_feedback_spv.h via tools/gen_sampler_feedback_spv.sh),
copy back. Shader-side WriteSamplerFeedback + decode are NOT yet exercised by a real title (RE8 only checks the bit):
needs a synthetic test or a game that uses feedback maps.
Remaining fake audit: `BEER_DXR_FEATURES` path hard-codes OPTIONS/OPTIONS1 (incl. TotalLaneCount 0x2800) - opt-in only.
Former plan for reference: **NEXT (user, 2026-11-12): remove every load-bearing fake, first sampler feedback.** RE8 RT only works with
`BEER_FAKE_FEATURES=32 BEER_FAKE_OPTIONS7=feedback` (it gates its SM 6.5 ray-query pack on SamplerFeedbackTier != 0).
Plan: (1) enable VK_EXT_shader_image_atomic_int64 (supported), report tier 0.9 like vkd3d-proton (enough for FL 12_2);
(2) formats 189/190 as R64 storage images on the mip-region grid (CreateCommittedResource2/Placed1 SamplerFeedbackMipRegion);
(3) ID3D12Device8::CreateSamplerFeedbackUnorderedAccessView; (4) translator: bind dxil-spirv FeedbackTexture2D(Array)
(its WriteSamplerFeedback* lowering emits R64 image atomics); (5) ResolveSubresourceRegion DECODE/ENCODE_SAMPLER_FEEDBACK
with own glslc compute shaders (MinMip / MipRegionUsed R8 layouts); (6) clears/barriers; (7) test RE8 RT with NO fake env
(shader dump shows SM 6.5 + RayQuery), plus RE8 non-RT gate. Also re-audit: no other fake answer may be needed by any game.
**Then, in order (agreed 2026-11-12):**
- (2026-11-13) RE9 crashes on EXIT (after Streamline shutdown, "pipeline library serialized"): WaitForSingleObject(0x0)
  WAIT_FAILED x5 from re9.exe+0x9e8c97, then SIGSEGV NULL read at re9.exe+0x5bc1987 and the "unhandled exception" crash
  dialog. Exit-path only; log re9_ngx4_3.log. Also: re9watch.sh miscounted old Xids (journalctl -S) and killed healthy
  runs - fixed (count before/after).
2. **RE8 RT performance**: user has seen RE8 do ~120 fps at 1.3x image quality with RT; Beer is lower, so something is
   holding it back. Same method as RE9: `BEER_BD12_GPU_PROF=1` (+ `BEER_BD12_GPU_PROF_FRAME`), `BEER_BD12_HITCH`, top
   shaders/ops, compare with Proton at the same spot; fix structurally (RE9 lesson: a single persistent-thread compute
   was 3-4 ms because TotalLaneCount was 32).
   First profile (2026-11-12 03:00, RE8 RT, 1.3x image quality, user spot: 90 fps at 1x, 83 fps at 1.3x; profiled
   77 fps, 12.1 ms GPU/frame, log /mnt/hdd2/beer-tools/logs/re8_rtprof.log): ~800 tiny compute dispatches per frame
   from three shaders = ~3 ms/frame (25%): `3d10379a895ac9` ~176/frame ~7 us each (9.6%), `8bf9b48baee646` and
   `52cfdfb90ad7d0` ~319/frame each, always paired, ~2.5-3.5 us (15%). Then draw `4fc334bd4118ba` 6.6% (1/frame),
   draw-idx-ind `a053dcc1f8001c` 4.9%, copy-img 4.5%. ~145 barriers, ~12 full drains, ~57 render passes per frame.
   **User (2026-11-12): Proton reaches ~120 fps with the SAME settings at that spot => Beer-side gap (~83 vs ~120).**
   **RE8 RT hang at 1.3x image quality (2026-11-13): reproducible at the TITLE (no input), Xid 109, every launch;
   1.0x runs fine.** Checkpoints: compute `eca0c15f9fa350f2` (32535x1x1 groups, 1/frame, shadow-map sampling loops,
   one float-march loop `max(|x-.5|,|y-.5|) > .5`, loops bounded by `i > cbv.y - 1`) started and never finished;
   the dispatch before (`d91ee10add7210bb`, 8160 groups) completed. RULED OUT (each still hangs): list-start barrier
   (`BEER_BD12_LIST_BARRIER=list`), clear pre-drain (`CLEAR_SYNC=full`), every draw/dispatch serialized
   (`BEER_BD12_SYNC_ALL=1`), no driver disk cache (`__GL_SHADER_DISK_CACHE=0`), texel path (`BEER_BD12_SSBO=0`),
   per-draw binding (`BEER_BD12_ROOT_PUSH=0`), no scalar layout (`BEER_DXIL_SCALAR_LAYOUT=0`, new switch), newer
   dxil-spirv 31871f3 (vkd3d HEAD pin; /mnt/hdd2/beer-tools/dxil-spirv-new), legacy structurizer (`BEER_DXIL_LEGACY_STRUCTURIZER=1`,
   new switch; output then matches vkd3d's dump 5590605fbcc2577a.spv: 9 loops, 193 phis), and the PRE-SESSION build
   (4556c21 worktree /mnt/hdd2/beer-prev) => not a BD12Perf regression; the old "RE8 RT hangs in 1-5 min" bug.
   GPU-side root-CBV snapshots (`BEER_BD12_SNAP_CS=1` + `BEER_BD12_TRACE_CS=<hash>`, dumped on SIGUSR1): the hung
   dispatch's root CBVs look like the previous (completed) one's. => bad DATA from another resource at 1.3x: an
   earlier pass's output or a resource Beer backs differently at the larger size (placement/aliasing, image views,
   VRAM pressure). Also fixed on the way (generic): VERTEX_AND_CONSTANT_BUFFER state now includes SHADER_READ (root
   CBVs are read by address, as vkd3d-proton does).
   Matrix: RT on @1.0 OK, RT off @1.3 OK, RT on @1.3 HANGS (title, every launch). => RE8's ray-query passes produce
   bad data at the larger size (likely NaN or a mis-sized RT output); the hung shader's float-march loop
   (`max(|x-.5|,|y-.5|) > .5`) never exits on NaN. Next: find the RT pass feeding it (ray-query compute shaders run
   just before; check their output image/buffer sizes at 3328x1872 and TLAS/scratch handling), e.g. GPU-snapshot their
   UAV outputs for NaNs.
   Frame trace at the hang (frame 6484, `BEER_BD12_TRACE_FILE` + `[TRACE] dispatch ... root-push` line, new): #522
   `1746692719880f28` (8160 groups, RAY QUERY) -> #523 `ca1ddb8fbcb8d57f` (32535, RAY QUERY) -> #524 `d91ee10add7210bb`
   (8160, completes) -> #525 `eca0c15f9fa350f2` (32535) HANGS. The hung shader consumes the two ray-query passes.
   **USER OBSERVATIONS (2026-11-13, do not lose):** (a) switching to 1.3x IN GAME works fine; only STARTING the game
   with ImageQualityRate=1.3 in config.ini hangs (at the title) => suspect a resource created at start-up at the 1.3x
   size (RT output / denoiser history / BVH scratch), not the RT passes at 1.3x in general. (b) The user's whole PC was
   running badly the previous day (2026-11-12); a later launch at 1.0x played well. Worth keeping in mind when
   comparing that day's fps numbers. RE8 config set back to ImageQualityRate=1.0 (backups in /mnt/hdd2/beer-backup).
   Next for the hang: GPU-snapshot the two ray-query passes' UAV outputs (NaN/garbage), and compare start-up resource
   creation at 1.0 vs 1.3 (sizes, placed/aliased, reserved).
   vkd3d-proton hint for RE9: RE Engine `PersistentClusterCulling` / `PersistentShadowClusterCulling` entry points get
   CLAMP_WAVE_SIZE_TO_THREAD_GROUP32 | ENABLE_FAIR_SCHEDULING (persistent spin-wait shaders) - check for RE9 stutter/perf.
   Full hashes: 283d10379a895ac9, fe8bf9b48baee646, e052cfdfb90ad7d0 (shader cache file prefixes).
   Next: dispatch sizes/barriers of the three (`BEER_BD12_TRACE_CS=<hash>` + `BEER_BD12_CALL_LOG=1`), whether their
   count/size depends on something Beer reports (like RE9's TotalLaneCount), Proton comparison at the same spot.
3. **DLSS: WORKS in RE9 (2026-11-13, user: "no issues when it's turned on").** Fixes (generic, matching what
   dxvk-nvapi/vkd3d-proton give NGX): (a) D3DKMTQueryAdapterInfo QUERYREGISTRY answers `NGXCore\NGXPath` (REG_SZ,
   the driver's wine folder, same as the NGXCore FullPath registry value) - NGX: "Path to driverStore found using
   QAI"; (b) NvAPI_D3D12_IsFatbinPTXSupported = TRUE when the NVX extensions work (vkCreateCuModuleNVX JITs PTX);
   "no" made NGX look for an arch-specific SASS set: InitCubins(0x4) -> -104; (c) CreateCubinComputeShaderExV2 modules
   use 64-bit texturing (VkCuModuleTexturingModeCreateInfoNVX) when VK_NVX_binary_import>=2 and
   VK_NVX_image_view_handle>=3; merged texture+sampler handles are 64-bit (vkGetImageViewHandle64NVX);
   (d) new NvAPI_D3D12_GetCudaIndependentDescriptorObject (0x0DDAC234): surface/texture 64-bit handles (sampler type
   unsupported, as in vkd3d-proton) -> NGX "Enabling texmode_raw"; (e) NV_D3D12_GRAPHICS_CAPS: CUDA SM pair 0 (as
   dxvk-nvapi), fast UAV clear supported, VRS bit from the device. Log check: `[NVAPI] CreateCubinComputeShader(...,
   64-bit texturing) -> 0` x ~80. DLSS-G still off: "not supported on current hardware" + Reflex entry points absent.
   (old notes) DLSS visibility: RE9 (Streamline sl.interposer) and other games do not detect DLSS. Log shows Streamline trying
   `nvngx_update.exe` for sl_dlss / sl_dlss_g / sl_reflex. Find why the plugins fail (NGX/nvngx.dll path, NVAPI entry
   points, CUDA interop via bd12_cuda). Fixing it may give DLSS and DLSS frame generation together.
3b. **DLSS frame generation (RE9), in progress 2026-11-13.** Done: D3DKMTQueryAdapterInfo KMTQAITYPE_WDDM_2_7_CAPS
   (type 70) answers HwSchSupported|HwSchEnabled|EnabledByDefault on NVIDIA (Streamline checks it per adapter LUID; was
   0 => "DLSS-G not supported on current hardware"). Now sl.dlss_g loads ("max generated frames 1", correct for RTX 40),
   the option can be selected, but no frames are generated. Missing (all implemented by dxvk-nvapi under Proton):
   NvAPI_D3D12_SetAsyncFrameMarker (0x13C98F73), NvAPI_D3D12_CaptureUAVInfo (0x6E5EA9DB), and all of Reflex
   (SetSleepMode/Sleep/SetLatencyMarker/GetSleepStatus/GetLatency/NotifyOutOfBandCommandQueue: "-3 no implementation").
   Plan: CaptureUAVInfo (UAV GPU address/size); real Reflex on VK_NV_low_latency2 + VK_KHR_present_id on the presenter
   swapchain (driver has low_latency2 rev 2, present_id, present_wait); then test FG presentation through Beer's
   swapchain.
   **Implemented 2026-11-13:** CaptureUAVInfo (bd12_cuda_uav_created), SetAsyncFrameMarker, NotifyOutOfBandCommandQueue,
   real Reflex (vulkan_presenter.c `g_ll`: latency swapchain, vkLatencySleepNV + timeline wait, markers, timings).
   Reflex is offered from the device caps (Streamline probes it before the first swapchain; a device-existence check
   made Streamline turn Reflex off). Every new latency swapchain gets an explicit sleep mode (off until the game sets
   one, as vkd3d-proton does); GetLatency is a full 64-frame history or empty.
   **Symptom: RE9 stops after 3-15 frames at the title when Reflex is on, 0 BD12 FPS lines, GPU idle, every queue
   retired, no thread in host code; the sim thread spins in Sleep(1) at re9.exe+0x935f3 (its frame limiter).** Cause:
   loader.c is built with `-mno-sse`, so its ms_abi functions never save XMM6-XMM15 (Windows nonvolatile). NvAPI
   pointers from nvapi_QueryInterface were called directly (not through an import thunk), so the Reflex sleep reached
   the NVIDIA driver with the game's XMM6 live; the driver zeroed it. XMM6 held the limiter's QPC frequency divisor:
   elapsed = ticks / 0 = -inf (limiter field +0x34c), never past the target, so the loop never ended. A/B: latency
   swapchain off = runs; sleep alone = hangs; markers alone = runs (no SSE use deep enough). FP control (MXCSR/x87) was
   unchanged. **Fix (generic):** nvapi_QueryInterface hands out `beer_guest_com_entry` trampoline entries (they save
   XMM6-XMM15 and switch to the host call stack, same as COM vtables since the RE8 GetDisplayModeList bug); that
   function is now locked (NvAPI and objects are created on many threads). Verified: RE9 with Reflex fully on, 103 FPS
   lines, 12000+ driver sleeps. **Rule: any function pointer from loader.c that the guest calls directly must go
   through beer_guest_com_entry** (or code built with SSE that saves XMM itself, like graphics/d3d12v and
   vulkan_bridge.c). Diagnostic kept: `BEER_REFLEX_LOG=1` (every Reflex call, args, result; sleeps; marker counts).
   **DLSS FG: WORKS in RE9 (user, 2026-11-13).**
3c. **RE9 DX12 Ultimate (mesh-shader path) floors/walls missing: FIXED 2026-11-13 (user: "it works now").**
   **Symptom: with `BEER_DXR=1 BEER_BD12_VRS=1 BEER_BD12_MESH=1` (config AllowMeshShader=Enable) floors and some
   walls are not rendered at all; buildings look dotted (LOD dither); AllowMeshShader=Disable renders fine.**
   **Cause: OPTIONS3 BarycentricsSupported was 0.** RE9 draws that geometry with SV_Barycentrics pixel shaders
   (SV_Position + PrimitiveID + SV_Barycentrics, as Proton's dumps show) only when barycentrics are supported.
   **Fix:** VK_KHR_fragment_shader_barycentric enabled (modern->barycentrics), dxil-spirv
   DXIL_SPV_OPTION_BARYCENTRIC_KHR (in the caps key), OPTIONS3 f[4] reported when both are real.
   **Lesson: diff SPIR-V capabilities over ALL Proton dumps vs Beer dumps first** (FragmentBarycentricKHR proton=3
   beer=0 found it in one command after hours of per-pass digging).
   Also changed on the way (generic, kept):
   - Mesh->pixel stage linking: a mesh pipeline's PS is translated with the MS's OSG1/PSG1 signature map (location
     by semantic, per-primitive attributes PerPrimitiveEXT), cached under a link hash
     (beer_d3d12_translate_shader_rs_linked). Before, 0 of 1159 PS had PerPrimitiveEXT inputs (spec mismatch).
   - dxil-spirv (vendored): coherence inferred from thread-group barriers uses QueueFamily scope under the Vulkan
     memory model (was Workgroup), matching the GLSL450/Proton semantics. Did not fix this bug; review if perf drops.
   - Capture timing: traced-frame captures flush 3 presents later (RE9 submits its main view after the present).
     **The old "14/15 DispatchMesh args X=0" finding was this artifact**; real args were (45..2549,1,1).
   Diagnostics added: `BEER_BD12_SNAP_UAV=<cs hashes>` (UAV buffers after each dispatch, SIGUSR1),
   `BEER_BD12_CS_WATCH=<cs hashes>` (PSO creation + dispatch counts), trace lines for submit/signal/wait and
   indirect dispatches, `BEER_DUMP_SHADERS` now in the translation cache key (dump runs retranslate).
   RE8 gate after: 115-120 fps RT, no Xid. Open: RE9 run ends with ExitProcess(-1) at re9.exe+0x9ea20ce
   (also seen in one trace run, Xid 109 there) - check whether user-initiated.
4. **FSR frame generation (RE9)**: first just try the in-game option and see what breaks (FSR3 FG swaps the DXGI
   swapchain for its own and needs async compute/present queues); then implement what is missing.
**Rule 1: one item at a time, each with a "done" test; finish it before the next.** Anything new goes to the parked list
below unless it blocks the current item.
**Rule 2: architecture first.** Never push frame rate inside an inefficient design. The target architecture is root push +
descriptor buffers + storage buffers (vkd3d-proton shape). The per-draw descriptor path and heap mirror are retired,
not tuned. When a game is slower than Proton, first find the structural difference (binding model, queues, memory
placement, barriers, shader translation), then fix that. No per-game hacks, caps or fps tricks.
**Rule 3: measured against Proton.** Each game has a fixed save/spot with Proton numbers (fps, GPU W/load, RAM, VRAM).
Claims of "faster" or "fixed" need those numbers.

0. **Session start:** keep a read-only reference clone of vkd3d-proton at `/mnt/hdd2/beer-tools/ref/vkd3d-proton` (outside the Beer
   tree). It is a guide for design and behaviour only: never copy its code into Beer (user's rule; LGPL). Before any perf
   change, compare how vkd3d-proton handles that case structurally.
1. **Finish the base:** dxil-spirv 2.78 in third_party (built at /mnt/hdd2/beer-tools/dxil-spirv-new) + storage-buffer mode default.
   Done = RE8, RE9, RE4, PRAGMATA, GoT title render correctly, no Xid. Then commit.
   - 2026-11-11 evening: third_party/dxil-spirv is now 7506dc1 (2.78.0; old 2.75.0 .so kept beside it, old revision
     8434b06). SSBO mode is the default (`BEER_BD12_SSBO=0` = old texel path). Policy (layout hash ssbo_heap=3): every
     raw/structured heap view is an SSBO with set-3 offsets, as vkd3d-proton's shaders see them outside heap lowering
     (it also stores a texel sibling for odd strides; dxil-spirv cannot do 64-bit raw loads on texel buffers, so a
     stride-based texel rule dropped ~3000 GoT dispatches).
   - Validation on the new default (no env): RE8 OK (median 173 fps), RE9 OK (usual spot 62 -> 75-82 fps, GPU 96% /
     151 W), RE4 OK (heavy first-launch stutter = full re-translation + pipeline compile after the cache reset; settles),
     PRAGMATA runs (15k+ frames, ~75 fps in game) but stutters while moving: 240-490 ms hitches with pso=0 (no
     compiles), present 1.8 ms/call in those windows (frames late), cgroup 7.2 GB < MemoryHigh, no memory.events,
     ~234 MB swapped, VRAM 12/16 GB, DXGI QueryVideoMemoryInfo reports only ~0.9 GB usage to the game (suspicious:
     RE Engine streams by that budget). -> step 4 perf item. GoT title: to re-check.
2. **Correctness gate:** RE9 intermittent start-up GPU fault (unattended launch loops while the user is away) and the
   GoT gameplay hang (compute 524c7c2e7e8bd58d). Done = 10 clean launches per game.
   - 2026-11-16 (user: "work on GoT"): launch = GhostOfTsushima.exe with BEER_DLL_BUILTIN=winmm (the game folder's
     winmm.dll makes it ExitProcess(0)); manager entry still points at the 32-bit EOSAuthLauncher.exe. Still hangs
     entering gameplay (Xid 109 CTX SWITCH TIMEOUT). Findings:
     * 524c7c2e7e8bd58d = cloth solver (512 threads, 1x1x1, 6x float[512] shared, barriers in uniform loops); its
       sibling a7c5911970ce3c99 (float[1152]) hangs next when 524c is skipped (new BEER_BD12_SKIP_CS=<hash,...>).
     * Data valid at dispatch: record via ResourceDescriptorHeap-style table 1 (12 MB upload buffer, loop count 1 at
       +240), constraint list slot via record (21 entries, counts < 512). New snapshot tooling: BEER_BD12_SNAP_CS=1 +
       BEER_BD12_TRACE_CS=<hash> now also copies the table-1 record (root constant .x offset), follows header+116 to
       the constraint buffer (GPU copy) and prints the indexed heap slots (SIGUSR1).
     * vkd3d-proton (Wine, shader dump VKD3D_SHADER_DUMP_PATH, hashes differ; matched by shape: 409ca2e0f380fe2b =
       512 variant, 3b1df9cbc68098df = 1152) runs them in the new-game cutscene. Offline CLI
       (third_party/dxil-spirv/build/dxil-spirv, built 2026-11-16) on its DXIL: differences were (a) structurizer
       (Wine's vkd3d = legacy, 17 loops; Beer new, 13), (b) --ssbo-alignment 16 => offset table + 31 wave ops + 71
       bounds checks (vkd3d uses 4 on NVIDIA proprietary: minStorageBufferOffsetAlignment workaround), (c) raw
       access chains. Each tested in game: legacy structurizer (BEER_DXIL_LEGACY_STRUCTURIZER=1, now in the cache
       key), 4-byte alignment (BEER_BD12_SSBO_ALIGN=4, opt-in: not validated on RE8/RE9), raw access chains
       (BEER_VK_RAW_ACCESS_CHAINS=1): ALL STILL HANG. => not translation; runtime binding (descriptor targets, buffer
       sizes the shader queries, texel views) or data in a buffer not yet sampled.
     * New-game test found a separate, GENERIC FILE BUG (fixed): CreateFile mapped access only from GENERIC_READ/WRITE;
       FILE_GENERIC_WRITE (0x120116 = FILE_WRITE_DATA|FILE_APPEND_DATA|..., no GENERIC_WRITE bit) opened files
       READ-ONLY, so every GoT save write failed (game log "[NxSave] Failed to write to file (errorcode 0)": WriteFile
       returned FALSE without a last error) and New Game bounced back to the menu. Fix: beer_access_wants_write/read
       (win32_filesystem_policy.h, + tests) used for the open flags and the read-only native-hook shortcut; WriteFile
       sets ACCESS_DENIED/DISK_FULL/WRITE_FAULT and INVALID_HANDLE instead of 0. New diag "[FILE] CreateFileW(...sav|
       .part)" and "[FILE] WriteFile(...): not a file handle". GoT saves backed up: /mnt/hdd2/beer-backup/got-saves-1116-0325.
     * After the file fix New Game starts, and the OPENING CUTSCENE hangs in the same shader 524c7c2e7e8bd58d (Xid 109),
       where vkd3d-proton (Wine) runs it. => reproducible without the user's save (New Game -> cutscene).
     * Next: capture every resource the first dispatch touches (all heap indices it reads, texel views _18/_23, the
       RW position buffers _44), compare descriptor targets/sizes with what vkd3d binds; consider the per-draw path
       (BEER_BD12_ROOT_PUSH=0) and texel path (BEER_BD12_SSBO=0) as A/B for the binding model.
   - GoT gameplay hang, 2026-11-11 evening findings (step 2, in progress):
     - Same hang with every SSBO policy and with `BEER_DSTORAGE_CPU=1`; checkpoints always in compute
       `524c7c2e7e8bd58d` (1x1x1, 512 threads, workgroup arrays, loops, 64-bit raw loads; it never ran before SSBO mode).
     - Fixed on the way (generic, matches vkd3d-proton `d3d12_command_list_set_root_signature`): root arguments now
       survive a root-signature change (only per-draw constant scratch copies are invalidated). Did not fix the hang.
     - `BEER_BD12_TRACE_CS` (now prints every table slot + SSBO metadata + root constants) and `BEER_BD12_CALL_LOG=1`
       (per-list ring of the last 48 compute binding calls, dumped at the traced dispatch): GoT alternates root
       signatures (…2d50 / …3050) setting only table 1 (a 12 MB raw SRV, SSBO, meta offset 0) and root constants
       (word 0 = 0x1a1000, 0x1a1230, … per dispatch). Tables 2-5 (CBV x11, SRV x22, sampler x3, UAV x12) are never set.
     - Tables 2-5 are a red herring: all three cached translations read push words 0-3 only as dxil-spirv's uint4 load
       of the root-constant cbuffer b14 (component .x used). Inputs are correct: root constant .x (an offset stepping
       0x1a1000, 0x1a1230, ...) and table 1 = a 12 MB raw SRV (SSBO, meta offset 0, va 0x1cf90000).
     - So the loop comes from the *contents* of that 12 MB buffer at the dispatch (data not written yet / wrong:
       sync or an earlier pass), the same pattern as the RE9 multi-queue hang (1x1x1 compute looping on buffer data).
     - Next: extend `BEER_BD12_CAPTURE_CS` to descriptor-buffer dispatches (copy table-1 buffer range around the
       traced dispatch to readback, dump), load once, decode what the shader parses at that offset; find who writes
       the buffer (copy queue / DirectStorage / earlier dispatch) and whether its fence/barrier is honoured.
   - RE9 start-up fault seen again 2026-11-11 23:57 on the new default as **Xid 31 (MMU fault, channel 0xd)**: the GPU
     touched an unmapped address (stale/freed buffer VA, e.g. in a descriptor or BDA), more specific than the earlier
     13/32/69.
3. **Proton baselines** for each game (fixed save + spot), recorded in a table here. Sampler:
   `/mnt/hdd2/beer-tools/sample.sh <label> <process pattern> 20` (GPU util/W/VRAM, game RSS); fps from MangoHud
   (Proton, read by the user) and the BD12 fps log (Beer). Raw data: `/mnt/hdd2/beer-tools/baselines/results.tsv`.
   Same config.ini for both (RE Engine keeps it in the game folder). Saves: Beer's RE8 saves copied into the Proton
   prefix (3306354235) with `steam_emu.ini AccountId=1638` = Beer's SteamID account (backups in /mnt/hdd2/beer-backup).

   | Game / spot (2026-11-11) | Proton 11.0 | Beer (default) |
   |---|---|---|
   | RE8 castle | ~146 fps (1% ~100), GPU 91% 150 W, VRAM 8.4 G, RAM 3.5 G | ~144 fps (140-150), GPU 88% 167 W, VRAM 9.0 G, RAM 4.7 G |
   | RE8 light-shaft | ~110 fps (1% ~90), GPU 97% 257 W, VRAM 8.7 G, RAM 3.5 G | ~129 fps (121-137), GPU 96% 243 W, VRAM 9.4 G, RAM 4.7 G |

   | RE9 initial scene | ~70 fps (1% ~55), GPU 81% 122 W, VRAM 10.0 G, RAM 6.3 G | ~58 fps (57-59), GPU 80% 111 W, VRAM 11.4 G, RAM 7.6 G |

   RE9: Beer ~17% behind in the same scene. Both GPUs ~80% busy with the same idle share, so it is NOT a CPU/sync gap:
   GPU time per frame is ~13.8 ms (Beer) vs ~11.6 ms (Proton). RAM +1.3 GB, VRAM +1.4 GB.
   - Step 4 RE9 (2026-11-12): NULL UAV barriers now mapped like vkd3d-proton (UNORDERED_ACCESS state: all shader stages,
     SHADER_READ|SHADER_WRITE, + AS build with RT) instead of an ALL_COMMANDS drain: full drains 58.7k -> 3.2k per 2 s,
     RE9 58 -> ~62 fps (GPU ~12.9 ms/frame), no visual issues or faults. `BEER_BD12_UAV_BARRIER=full` = old drain.
     Gap now ~11%. Also: deferred frees no longer *wait* for the presenter's last blit (postponed instead;
     `BEER_BD12_REAP_WAIT=1` = old); no measurable fps change but removes a render-thread stall.
   - Reverted (opt-in `BEER_BD12_KEEP_ROOT_ARGS=1`): carrying root arguments across root-signature changes made every
     RE9 start fault (Xid 31 MMU fault in GR0_PBDMA, 3/3) even with a same-type check; GoT never needed it.
   - dxil-spirv device options like vkd3d-proton (2026-11-12): VK_NV_raw_access_chains enabled
     (`BEER_VK_RAW_ACCESS_CHAINS=0` disables), SCALAR_BLOCK_LAYOUT (per-component robustness only on AMD),
     CONSERVATIVE_SSBO_VECTORIZATION on NVIDIA; caps in the shader disk-cache key (`[DXIL] caps:` log line).
     RE9 initial scene ~62 -> ~63-64 fps, GPU 80% 113 W, VRAM 11.5 G, RAM 6.8 G: within noise, no visual change reported.
     So shader SSBO codegen is NOT the gap. GPU ~80% busy at LOWER power than Proton (113 vs 122 W) = bubbles/stalls,
     not ALU: next suspects are the single VkQueue (async compute serialized), ~27 full drains and ~70 render passes
     per frame. First start of this run hit the known startup Xid 31 (GR0_PBDMA); attempt 2 fine.
   - **REGRESSION found + fixed (2026-11-12, 02:45): VK_NV_raw_access_chains hangs RE8 at start-up** (Xid 109 CTX
     SWITCH TIMEOUT, frames stop; plain and RT configs). Bisected with env switches: list barrier / clear sync not it;
     `BEER_VK_RAW_ACCESS_CHAINS=0` alone fixes it. Now OPT-IN (`=1`); scalar block layout stays on. Suspect: raw
     access chains + Beer's SSBO heap offset emulation (SSBO_ALIGNMENT/offset buffer) in dxil-spirv; RE9 never showed
     a gain from it. Lesson: run the RE8 gate after every default change, not only RE9.
   - Command-list start barrier removed like vkd3d-proton (2026-11-12): Beer put an ALL_COMMANDS->ALL_COMMANDS
     MEMORY_WRITE->READ|WRITE barrier at the start of EVERY command list; vkd3d-proton emits none, and between
     submissions only on drivers that don't order them (not NVIDIA/AMD/RADV: one prebuilt barrier cb per submit).
     Beer now: `BEER_BD12_LIST_BARRIER=none|submit|list` (default none on NVIDIA/AMD/RADV, submit elsewhere; log
     "[BD12] submission ordering barrier:"). RE9 initial scene ~63 fps: NO change, started fine first try.
     => two vkd3d-shaped fixes, both no gain: stop guessing; next = per-pipeline GPU timing to find where the
     ~1-2 ms/frame goes.
   - **GPU profile found it: TotalLaneCount (2026-11-12).** `BEER_BD12_GPU_PROF=1` at the RE9 spot: one compute,
     `87034edcf26367` (LocalSize 32, ONE dispatch/frame, atomics + ring queue of 512 + polling AtomicOr loops =
     persistent-thread work queue), took 17-29% of all GPU time (3-4 ms/frame). Beer reported D3D12 OPTIONS1
     TotalLaneCount = 32 (one wave), so the game ran its whole queue on one wave. Now derived like vkd3d-proton:
     NVIDIA SMs x warps/SM x 2 (VK_NV_shader_sm_builtins; 4070 Ti S = 6336), AMD CUs x 64, else 32 x subgroup.
     Log `[BD12] TotalLaneCount`. Shader dropped out of the top list; profiled fps 50 -> 62; plain ~63 -> ~65-68.
     Symptom to search: "single compute dispatch dominates GPU time", "persistent threads", "work queue slow".
   - UAV clears no longer drain first (2026-11-12): pre-clear ALL_COMMANDS->TRANSFER barrier dropped (vkd3d-proton has
     none); UNORDERED_ACCESS state, UAV barriers (global + per resource) now include ALL_TRANSFER + TRANSFER_WRITE so the
     app's barriers order transfer-based clears. Post-clear TRANSFER->ALL kept. `BEER_BD12_CLEAR_SYNC=full` = old.
     RE9 spot: ~69-71 fps (Proton ~70), ~119 W, GPU busy fell 80% -> ~70%: Beer now needs ~10 ms GPU/frame vs
     Proton ~11.6 ms; the GPU waits on the game's CPU frame.
   - CPU profile at the spot (`BEER_PROF_SAMPLE=wait`, SIGUSR2 start/stop -> /tmp/beer-prof.txt; NOTE the BD12 SIGPROF
     sampler `BEER_BD12_SAMPLE` crashes RE9: no SA_ONSTACK and guest stacks are 16 KiB): excluding DirectStorage,
     ~70% of game-thread samples are re9.exe code, Beer's D3D12/sync code only a few % => game CPU bound, not Beer.
     DirectStorage worker ("DirectStorage W") spins one full core in user space: polling WaitForMultipleObjects +
     GetQueuedCompletionStatus + SRW fast paths that return immediately.
   - **I/O completion ports are now waitable (2026-11-12).** `BEER_WAIT_LOG_THREAD=DirectStorage` showed every
     `WaitForMultipleObjects(n=3, ms=5000)` returning WAIT_FAILED: one handle was the IOCP (0x34000000), which
     wait_handle_poll did not know. Now: a port is signaled while packets are queued (no dequeue), registered with
     the wait buckets (WAIT_OBJECT_IOCP) and notified by iocp_post; WaitForSingleObject on a port goes the same way.
     DirectStorage worker 100% -> ~7% of a core at the RE9 spot; fps unchanged (~69): the game itself is the limit.
     Symptom to search: "DirectStorage W thread 100% CPU", "WaitForMultipleObjects returns WAIT_FAILED".
   - **RE9 4-5 s freeze ~1 min into gameplay, every launch: FIXED (2026-11-12).** `BEER_WAIT_DIAGNOSTICS=1`: every
     game thread blocked ~4-5 s on normal waits; `BD12 PROF` showed `pso=3779ms/1` = one "pipeline build" that was
     really bd12_pipeline_cache_save(): GetPipelineCacheData of the WHOLE 1.1 GB VkPipelineCache + fwrite to ntfs-3g,
     run inline on the game thread that built the 25th new pipeline (once a minute). Periodic saves now run on a
     background thread (`beer-pcache`, nice 10), every 5 min (`BEER_BD12_PIPELINE_CACHE_SAVE_S`), and are skipped when
     the content hash is unchanged (cache hits count as "new" builds). NOTE: `BEER_PROF_SAMPLE` (SIGPROF) during RE9's
     load crashes the game (guest NULL access); use /mnt/hdd2/beer-tools/threadmon.sh (no signals) instead.
   - **RE9 load into gameplay ~50-60 s -> ~30 s; RAM 7.7 -> 5.2 GiB (2026-11-12).** Two caches were full:
     (1) NVIDIA's shader disk cache is keyed by executable: every Beer game runs as `./loader`, so all games shared ONE
     ~1 GB GLCache and evicted each other (RE9 recompiled ~900 pipelines, 60 s of compile time, on every load).
     The loader now sets, per program (unless already set): `__GL_SHADER_DISK_CACHE_PATH=<cache>/driver/<exe>`,
     `__GL_SHADER_DISK_CACHE=1`, `__GL_SHADER_DISK_CACHE_SKIP_CLEANUP=1`, `MESA_SHADER_CACHE_DIR`, `MESA_SHADER_CACHE_MAX_SIZE=10G`
     (as Steam does for Proton games; `BEER_DRIVER_CACHE=0` disables). (2) Beer's own VkPipelineCache file had
     stopped growing at 1.13 GB and cost ~1.5 GB RSS. On drivers with a disk cache (NVIDIA, RADV, ANV, Turnip, NVK)
     Beer now keeps an in-memory VkPipelineCache only (no file); others keep the file (`BEER_BD12_PIPELINE_CACHE=1|0`).
     Pitfalls found on the way: VK_NULL_HANDLE cache made RE9 ~60 fps (GPU 36%) - keep a cache object; the D3D12
     pipeline-library identity was only set inside the cache-file block (zero identity -> RE9 rebuilt every pipeline
     at the title, 85 s) - now always set.
     Result at the RE9 spot: ~100 fps (Proton ~70), GPU 72% 144 W, RAM 5.2 GiB (Proton 6.3), VRAM 11.3 GiB (Proton
     10.0). Unproven: the jump from ~70 may be the 8500M MemoryHigh throttle no longer being hit.
   - **RE9 camera-turn stutter: better, not gone (2026-11-12).** Proton is smooth there. New diagnostics:
     `BEER_BD12_HITCH=<ms>` prints, per slow frame, BD12 work (pso, heap/resource/view create, descriptor copies,
     submit), the presenting thread's waits (total + longest handle/caller), its user/sys CPU, faults and
     voluntary/involuntary switches; `BEER_BD12_GPU_PROF_FRAME=<ms>` (with GPU_PROF) sums GPU time per frame.
     Findings: no pipeline compiles in hitches, no GPU-time spikes (no frame >25 ms GPU), BD12 work ~3-8 ms; the rest
     was the game's own CPU work on the render thread (~20 ms user) with ~10 involuntary switches per frame.
     Root causes fixed (generic):
       (1) GetLogicalProcessorInformation(Ex) reported every logical CPU as its own identical core: now real cores
           from sysfs thread_siblings, SMT flag, hybrid EfficiencyClass (E-cores 0, from /sys/devices/cpu_atom/cpus or
           max-frequency classes). Log `[LOADER] CPU topology`.
       (2) New guest threads inherited the creator's affinity (Linux) instead of the process affinity (Windows): RE9
           pins its spawner, so 57 of 71 threads shared 10-11 logical CPUs incl. E-cores. win_thread_trampoline now
           resets affinity to the process mask. Now 67 threads on 0-19, 3 deliberately pinned.
     After: involuntary switches per hitch 10 -> 3, user reports "better, not the best yet". Remaining hitch frames
     (~30-45 ms) are still ~20 ms of game CPU on the render thread. Next ideas: per-API call counts on the render
     thread without BEER_API_TRACE (trampoline counter), CPU sets (GetSystemCpuSetInformation is only an export name),
     SetThreadIdealProcessor is ignored. NOTE: BEER_PROF_SAMPLE (SIGPROF) crashes RE9 in gameplay too.
   RE8: fps parity / ahead. Gaps: RAM +1.2 GB, VRAM +0.6 GB, castle power +11%; one 4 s stall on the way to the
   light-shaft spot (unprofiled). User suspects the Proton RE8 run has an issue of its own.
4. **One game at a time to Proton parity** (within ~10% at its spot, renders right): RE8 (RT, light-shaft pass) -> RE9
   (DX12U mesh geometry, performance) -> GoT (cursor, gameplay).

Parked: multi-queue (unsafe on RE9), RE4 1080p cap, 32-bit/WoW32, RE8 RT descriptor-buffer hang (re-test after item 1),
Stellar Blade/BoR/Onimusha/WWM regression checks.


RE9 Path: /home/tejas/Game/Resident Evil Requiem/re9.exe 
## Ghost of Tsushima startup investigation (2026-11-10): locale contracts fixed; cookie overwrite captured

- Reproduced with `BEER_DLL_BUILTIN=winmm`, default descriptor-set path, native bundled MSVC runtimes and no full API trace. The game still stops with FAST_FAIL 2; **startup is not fixed**.
- **Generic locale fixes** in `loader.c`: `GetLocaleInfoEx` now shares `GetLocaleInfoW` instead of returning fabricated zeroes for most `LOCALE_RETURN_NUMBER` queries (and incorrectly returning LCID 0x409 for ANSI code page type 0x1004). W/A numeric language IDs parse hexadecimal; code pages and other LOCALE_I fields parse decimal. Supported NOUSEROVERRIDE/USE_CP_ACP modifiers no longer obscure the type; numeric queries reject string fields; negative capacities and NULL/nonzero-capacity buffers fail. Added US/Japan IGEOID, observed in GoT's filtered trace. SENGLANGUAGE now consistently returns `English`, not `English (United States)`.
- Added real Win64 wrapper tests in `tests/native_loader_contract_test.c`: negative control failed before the fix; numeric Ex/W/A parity, en-US/ja-JP language IDs/code pages/calendar/geographic IDs, buffer guards, flags and invalid parameters pass. Full `make test-input` passed before the final IGEOID/test additions; final validation below/in subsequent notes. A 75 s RE8 regression run reached 2560x1440 swapchains without a crash (timeout 124 is the intentional stop, not proof of long-term stability).
- **New precise crash evidence**, not a guessed DirectStorage async-write problem: a hardware watchpoint catches `msvcp140.dll+0x4981` (`movups xmm0,[rdx]`, Intel operand order: destination `[rdx]`) zeroing the cookie during the **search-phase catch-object copy**, before `RtlUnwindEx`. The failing run is on the launch/main thread. Native `std::runtime_error` copy construction targets `0x11e178`, derived from establisher `0x11e0f0` + the decoded catch displacement `0x88`; its 16-byte write at `0x11e180` overlaps the valid cookie at `0x11e188` (frame+0x98). Cookie initially equals the global cookie XOR frame RSP. Then target-frame GS checking during unwind correctly detects the corruption.
  - The game's catch descriptor names `std::runtime_error` (type RVA 0x198afd0); catch funclet RVA 0x10cb940, cleanup RVA 0x10cb930. The executable's cleanup for the catch object is tiny (`0x14040a590` only resets its vtable), whereas native MSVCP's copy writes a vtable plus exception data. **Investigate this apparent catch-object layout/type-copy mismatch and the original locale construction failure; do not patch cookies, catch offsets or the guest binary.**
  - Debugger-only attempt to change the target's dispatcher-context RSP to the establisher did NOT fix it. Changing every frame's RSP also breaks traversal; no such source changes retained. Do not treat the post-unwind-context theory as established.
  - Filtered `BEER_API_TRACE=1` changes exception entry context (RIP becomes a host wrapper, no unwind metadata) and can abort differently. Use `BEER_EXCEPTION_DIAGNOSTICS=1` without API tracing for the real failure.
- Evidence in `/mnt/hdd2/beer-trace/`: `got-baseline-20261110.log`, `got-locale-fixed-20261110.log`, `got-cookie-watch-20261110.log`, `got-copy-probe-20261110.log`, `got-target-context-probe-20261110.log`, `got-input-tests-20261110.log`, `got-re8-gate-20261110.log`. GDB needs SIGSYS/SIGSEGV/SIGILL passed to Beer's handlers and SIGTRAP suppressed after `start`; otherwise it stops before the useful guest path. No speculative SEH/assembly changes made.

## Session 2026-11-12 summary (BD12Perf, staged, not committed)

| | before | after | Proton |
|---|---|---|---|
| RE9 initial scene fps | ~62 | ~100 | ~70 |
| RE9 RAM | 7.0-7.9 GiB | 5.2 GiB | 6.3 GiB |
| RE9 load into gameplay | 50-60 s | ~30 s | - |
| RE9 4-5 s freeze after load | every launch | gone | - |
| RE9 camera-turn stutter | yes | better, not gone | smooth |
| RE8 RT | hung within minutes, needed fake DX12U | works, real sampler feedback | - |
| RE8 RT 1.3x at user spot | - | ~83 fps | ~120 fps (open) |

Generic changes (all default on unless noted; opt-outs): real TotalLaneCount; UAV clears without pre-drain
(`BEER_BD12_CLEAR_SYNC=full`); no command-list start barrier on NVIDIA/AMD/RADV (`BEER_BD12_LIST_BARRIER=list|submit`);
waitable IOCP handles; pipeline-cache saves on a background thread, hash-skipped, 5 min (`BEER_BD12_PIPELINE_CACHE_SAVE_S`);
per-game driver shader cache (`__GL_SHADER_DISK_CACHE_PATH`..., `BEER_DRIVER_CACHE=0`); in-memory VkPipelineCache only
on NVIDIA/Mesa (`BEER_BD12_PIPELINE_CACHE=1` for the file); pipeline-library identity always set; real CPU topology
(cores/SMT/EfficiencyClass); new threads start on the process affinity; real sampler feedback tier 0.9 + FL 12_2 when
DX12U is complete; scalar block layout + conservative SSBO vectorization in dxil-spirv; raw access chains OPT-IN
(`BEER_VK_RAW_ACCESS_CHAINS=1`, hung RE8). Diagnostics: `BEER_BD12_HITCH`, `BEER_BD12_GPU_PROF_FRAME`,
`BEER_WAIT_LOG_THREAD`, tools: /mnt/hdd2/beer-tools/{re9watch.sh,sample.sh,threadmon.sh}.
Next session: RE8 RT gap vs Proton (tiny-dispatch pattern above), DLSS visibility, FSR FG, RE9 camera stutter,
RE9 start-up Xid 31 @0x04fa1000.

## RE8 ray tracing "super dim / shadows too dark" (2026-11-09, night): the game picks its SM 6.0 shader pack without sampler feedback

**Symptom.** RE8 with ray tracing on: the image is very dim and areas in shadow are almost black, even with AO. The only DXR work is two
DispatchRays a frame on an empty RG_Main pipeline (state object #66). Proton with the same config.ini looks right.

**Root cause.** RE8 ships two complete shader packs. It loads the SM 6.5 pack, the one whose 60-odd compute shaders use inline
ray queries (RT GI and shadows), only when the device is DX12 Ultimate: DXR 1.1, VRS tier 2, mesh shader tier 1 **and sampler
feedback** (OPTIONS7 word 1). Beer reports SamplerFeedbackTier 0, so RE8 used the SM 6.0 pack: no ray-query shaders, RT only as the
empty DispatchRays. Shader model, OPTIONS5 tier, feature level and adapter identity were all already right.

**How it was found.**
- vkd3d-proton dump (VKD3D_SHADER_DUMP_PATH): every DXIL is SM 6.5 and 62 SPIR-V modules declare RayQueryKHR (capability 4472).
  Beer's `BEER_DUMP_SHADERS` dump: all SM 6.0/6.3 and 0 ray-query modules. The DXIL program-version histogram is the quickest test
  of which pack loaded.
- `BEER_FEATURE_LOG=1` lists every CheckFeatureSupport answer. Bisection with `BEER_FAKE_FEATURES=30,32` (SM 6.5 pack), then the
  real `BEER_BD12_VRS=1 BEER_BD12_MESH=1` (still SM 6.0), then adding `BEER_FAKE_FEATURES=32 BEER_FAKE_OPTIONS7=feedback`
  (SM 6.5 pack): sampler feedback is the deciding bit.
- At the title no sampler-feedback resources (formats 189/190) or CreateSamplerFeedbackUnorderedAccessView calls appear: RE8 seems
  to use the bit only as the DX12U test.

**Status.** With `BEER_FAKE_FEATURES=32 BEER_FAKE_OPTIONS7=feedback` (plus `BEER_DXR=1 BEER_BD12_VRS=1 BEER_BD12_MESH=1`)
the user confirmed correct RT shadows/brightness. The proper fix is real sampler feedback (MinMip / MipRegionUsed), so the
DX12U answer is true and needs no fake.

### Then: GPU hangs (Xid 109 CTX SWITCH TIMEOUT / Xid 13) and overexposure with root push on the SM 6.5 pack

**2026-11-12, 02:46: user confirms RE8 RT works** on the BD12Perf defaults (root push + descriptor buffers + SSBO heap,
vkd3d-style UAV barriers, no list-start barrier, real TotalLaneCount, clears without pre-drain, raw access chains OFF),
launched with `BEER_DXR=1 BEER_BD12_VRS=1 BEER_BD12_MESH=1 BEER_FAKE_FEATURES=32 BEER_FAKE_OPTIONS7=feedback`. No Xid in
the session. The old 1-5 min hang did not reproduce. Still needed: real sampler feedback so the DX12U fake goes away.

- Root push off (per-draw everything): correct RT, correct exposure, stable.
- Root push, heap mirror (`BEER_NO_DESCRIPTOR_BUFFER=1`): overexposed / pulsing dark; hang seen before the push fix.
- Root push, descriptor buffers: correct image, but GPU hang within 1-5 minutes in game; the NVIDIA driver then segfaults
  in vkCmdDispatch (libnvidia-glcore +0x105b077) — the crash is fallout of the hang, check `journalctl -k | grep Xid`.

Fixed on the way (generic):
1. **Push-constant cache per bind point** (`bd12_cmd_push_root_arguments`): Vulkan has one push-constant store per command
   buffer, shared by all bind points. Skipping a push because this point's cache matched let a root-push shader read
   the graphics or per-draw pipeline's constants as heap indices. Now any other push (`bd12_cmd_push_disturbed`) clears
   both points' caches.
2. **Descriptor-buffer heap array is VARIABLE_DESCRIPTOR_COUNT** (VUID-vkCmdSetDescriptorBufferOffsetsEXT-pOffsets-08063).
3. **BLAS updates repeat the source build's maxVertex** (VUID-vkCmdBuildAccelerationStructuresKHR-pInfos-03764): RE8
   passes a different VertexCount on PERFORM_UPDATE; `BD12AccelStruct.max_vertex` keeps the build's values.
4. **TLAS SRVs in the mutable heap** (descriptor buffers, RT on): `VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR` joins the
   mutable list (`bd12_db_accel_in_heap`), so inline-ray-query shaders with the TLAS in a descriptor table translate for
   root push (`accel_in_heap` in the root layout); a root-SRV TLAS uses its address (BDA). Resource stride stays 16.

Tools added (diagnostic): `BEER_BD12_ROOT_PUSH_SKIP=16bit|cs|gfx|cs/<mask>=<v>|cs!/<mask>=<v>|<hash>` sends matching
shaders to the per-draw path (bisection: hash-bit masks, inverted when several culprits exist);
`BEER_BD12_TRACE_CS=<hash>` logs a root-push dispatch's table descriptors at record vs submit; GPU checkpoints
(`BEER_VK_CHECKPOINTS=1`) now cover AS builds (200), AS copies (201), DispatchRays (202); `kill -USR1` dumps them.
Vulkan validation: Steam's `libVkLayer_khronos_validation.so` with a hand-written manifest (`VK_LAYER_PATH`).

Open: the descriptor-buffer hang happens even with every compute shader per-draw (graphics root push only), so it is
specific to descriptor-buffer mode, not to compute translation. The shader caught in the dumps (eca0c15f9fa350f2,
0638eae42a3b43f2, 2aea685ea7f2f63f) has bounded loops: a victim of bad data or a bad descriptor. Root arguments are
cleared on every root signature change (vkd3d-proton keeps them) — unset tables push index 0 instead of a null slot.

## Shader cache location chosen by the manager (2026-11-09)

- The loader reads **`BEER_CACHE_DIR`**. Vulkan pipeline caches (`pipelines-<gpu>-<driver>-<exe>.bin`) go there,
  translated shaders in `shaders/` (`BEER_SHADER_CACHE_DIR` still overrides that subfolder). Without it the loader
  falls back to `$XDG_CACHE_HOME/beer` or `~/.cache/beer`.
- Manager: the setting `shader_cache_dir` (default `~/.beer/cache`, with the rest of the manager's files) is the
  "Shader cache folder" row in Loader settings and is passed on every launch. `storage.migrate_cache()` moves the
  old `~/.cache/beer` there once, by rename: the disk is nearly full, so no copy. On another filesystem it starts
  empty. Done and verified: SB loaded its pipeline cache and shaders from ~/.beer/cache.

## Known-folder GUIDs fixed; automatic pipeline release (2026-11-09)

- **KNOWNFOLDERID table** (platform/win32_filesystem_policy.h): Profile, RoamingAppData, LocalAppData and
  ProgramData had wrong GUIDs (only the first 4 bytes right), so `SHGetKnownFolderPath` answered "not found".
  Unreal Engine games then fell back to saving next to the executable (`Binaries/Win64/<Project>/Saved`). With the
  fix they use `%LOCALAPPDATA%\<Project>\Saved`, as on Windows/Proton (checked with Stellar Blade). The
  filesystem-policy test had the same wrong GUID and is corrected.
  - Saves copied (originals left in place): Stellar Blade and Chained Together, to
    `~/.beer/prefixes/default/drive_c/Users/Player/AppData/Local/<Project>/Saved`. Beast of Reincarnation had
    only config/logs in its fallback folder.
- **Automatic pipeline release** (bd12_com_list.c `keep_pipelines`): pipelines are kept by default. Every 64
  creations the resident size is checked against a budget: `BEER_BD12_PIPELINE_BUDGET_MB`, else 60% of
  min(cgroup memory.max, MemTotal). Once over it, compile-at-create switches to warm-and-release (sticky, logged as
  "[BD12] memory tight"). `BEER_BD12_RELEASE_PIPELINES=1/0` forces release/keep.
  - WWM, 150 s under the 9 GB cap: automatic peak 8.25-8.46 GB, settles ~7.8-8.0 GB, no OOM. Forced release:
    peak 8.39, settles 8.0. With shared layouts, pipelines no longer dominate WWM's memory.

## RE4 Remake status (2026-11-09, later): past the logos, into the first-run menus

**Fixed: the post-logo stall was Beer's Media Foundation decoder teardown** (`media/media_foundation.c`). It was not the job system or the null mesh PSO.
- After the logo movie hits EOS, RE4's movie thread runs a handshake: it sets a flag at `obj+0xa9`, then waits on the event at `obj+0x4dd0`. A per-tick callback sets the event, and the woken side calls `Flush(ANY)` and `SetCurrentPosition(0)`.
- Beer's `SetCurrentPosition` restarts the decoders, and `mf_source_reader_stop_decoder` called `waitpid` on the old ffmpeg. That ffmpeg was blocked in `anon_pipe_write`, because its pipe still had a reader: the pipes were created without O_CLOEXEC, so ffmpeg processes spawned later for the second reader inherited the read end. The movie thread never returned, so the per-tick callback never ran.
- Fix: decoder pipes use `pipe2(O_CLOEXEC)`, and `stop_decoder` closes the pipes and sends SIGTERM before `waitpid`. These are generic fixes for every game that seeks or flushes an MF source reader.
- Result: ~100 fps, and input via the control socket works. The flow reaches Initial Settings, brightness, accessibility notice, display area, and the "Sending Play Data" consent screen, where I stopped (the user's choice). The two "graphics PSO without VS" rejections still happen but are harmless here.
- User confirmed: RE4 works and renders in-game. **Open: resolution will not go above 1080p.** Lead: RE4's log shows `GetDisplayModeList format=28 -> 11 modes (largest 1920x1080@60)`, while RE8 swapchains at 2560x1440. Check DXGI output mode enumeration and the reported desktop size.
- New diagnostic: `BEER_DUMP_IMAGE=<file>` writes the main image as it is in memory on `kill -USR1`, for disassembling unpacked code: `objdump -D -b binary -m i386:x86-64 --adjust-vma=0x140000000`. Use `BEER_API_TRACE_COUNT` and `BEER_API_TRACE_FILTER` to trace past the first 6000 calls.

## RE4 Remake status (2026-11-09)

The GPU check now passes (on RE9Compat). The device and swapchain are created, the startup logos render correctly
(~70-80 fps; screenshot via the control socket `{"cmd":"screenshot"}`), and then the game **stalls right after the
logos**, at 0% CPU with no more frames.
- **Stall mechanism (deterministic):** the job coordinator spins on `TryAcquireSRWLockShared(0x395b0ed0)` + Sleep(1).
  The lock's holder took it exclusively and then waits INFINITE on an auto-reset event. A job worker created that
  event as one of a pair right before, and nothing ever sets it: no SetEvent/NtSetEvent, fence completion,
  WASAPI SetEventHandle or close.
- **Correlated:** immediately before the stall, BD12 rejects two pipeline streams "graphics PSO without VS": no VS
  subobject, AS/MS/PS present with null bytecode. Same with BEER_BD12_MESH=1, with VRS, and with fake sampler
  feedback (DX12U set). The likely story: a pipeline-build job fails on the empty mesh pipeline and never signals
  its completion event. Open question: why the shader bytecode is null.
  - Not registry: CurrentVersion is seeded, and a realistic UBR made no difference.
  - Not loose-file misses: those are normal pak probing.
- Fixes made on the way, all generic:
  - `ID3D12Device1::SetEventOnMultipleFenceCompletion` implemented (was E_NOTIMPL; all/any, NULL event blocks);
    ComWaiter takes fence arrays.
  - Windows CurrentVersion UBR = 5371 (was 0), plus LCUVer.
- Next: find why RE4's mesh-pipeline bytecode is null. Options: compare with Proton (do the same PSOs get real
  MS/AS bytecode there?), or trace the engine's shader-library lookup for that pipeline.

## Ghost of Tsushima without OnlineFix (2026-11-09, evening) — renders, then fast-fail 0xC0000409 on a DirectStorage thread

- **Launcher:** `EOSAuthLauncher.exe` is PE32 (Online-Fix EOS Auth Launcher: logs into Epic with OnlineFix's credentials via `OnlineFix/EOSSDK-Win32-Shipping.dll`, sets env vars, CreateProcessW the game). Started directly, OnlineFix (loaded by the game folder's `winmm.dll` proxy) shows "Launch game from EOSAuthLauncher.exe". Not worked around; instead:
- **New generic switch `BEER_DLL_BUILTIN=name[,name]`:** DLLs Beer always serves itself, ignoring an application-directory copy (like a Wine builtin override). Checked in the static-import app-local path and in `guest_dll_load`. With `BEER_DLL_BUILTIN=winmm` OnlineFix never loads, and the game runs on its Steam emulator files.
- **Result:** the game's own launcher window (790x445) appears; Enter (Play) via the control socket starts the game. It creates the device and swapchain and renders (~360 fps, menus/intro) for ~20 s.
- **Current stop:** `UnhandledExceptionFilter: code=0xc0000409 p0=2` (FAST_FAIL_STACK_COOKIE_CHECK_FAILURE) at RVA 0xd0dcb4 on a worker thread whose stack is mostly `dstoragecore.dll` frames (+0x66178, +0x15fb10, +0x2fa72, +0x34248, +0x32fe9, +0x160450). The game RVA 0x449211 on that stack belongs to key-name code (GetKeyNameTextW; Beer's version is size-safe) and is probably stale.
  - Under `BEER_API_TRACE` the game exits with ExitProcess(0) instead (timing-dependent).
  - Checked and correct: GetKeyNameTextW, GetQueuedCompletionStatus(Ex).
  - Noted: `DeviceIoControl` is a stub returning FALSE without SetLastError (DStorage calls it with FSCTL 0x90448 / 0x900fc per file).
  - Next: find which call corrupts the DStorage thread's stack (e.g. a write into an OVERLAPPED/IO_STATUS_BLOCK after its frame returned, or a structure-size mismatch). Try `BEER_DSTORAGE`-off / builtin dstorage, or watch the cookie slot.
- **Unhandled-exception report** now lists return addresses from any thread's stack (`process_vm_readv`), and guest DLLs as module+offset.
- **Later the same evening, generic fixes found through GoT:**
  1. **Guest exception handlers run on the guest stack** (`seh_call_handler_on_guest_stack`, hooked into win32_seh.c through `beer_seh_set_handler_caller` and used by RtlUnwind's handler calls).
     - Before: language handlers, and through them C++ catch blocks and `__finally`, ran on Beer's host-call stack, sharing it with Beer's API frames.
     - Now: the handler runs below the deepest live guest data (exception frame, Beer caller frame, record/context/dispatcher); the TEB describes the guest stack while it runs; the host-call stack top is lowered below the dispatcher's frames (reset in `beer_prepare_direct_guest_resume`).
     - The unwinder treats the wrapper's return address (`beer_seh_handler_return`) as the dispatcher boundary and continues from the exception context, as Windows unwinds through KiUserExceptionDispatcher.
     - `BEER_SEH_HOST_STACK=1` restores the old behaviour (diagnostic).
     - RE8 80 s gate passes; SEH unit tests pass.
  2. **GetLocaleInfoW/Ex:** added the en-US date/time/calendar, day and month names, monetary/sign and ISO-name LCTYPEs. LOCALE_ILDATE (0x22) and its neighbours were missing, so the UCRT's `setlocale` and `std::locale(".OCP")` failed and threw `std::runtime_error`.
  3. **Descriptor liveness race** (`bd12_descriptor_alive`): `d->image` / `d->source_buffer` are now read once. Another thread rewriting the slot made the second read NULL (AV at 0x78 inside Beer while recording).
  4. **Descriptor table lookups** skip heaps without descriptor storage, and a near-NULL descriptor pointer is logged once and treated as null (defensive; never seen firing).
  5. **Manager:** new switches (root push, multi-queue, mesh, VRS, DXR, pipeline release/keep/compile mode, pipeline library, shader/pipeline caches, fullscreen cursor, single window, CPU DirectStorage, video blit) and a "Loader values" group (BEER_DLL_BUILTIN, BEER_DLL_PATH, pipeline budget, VRAM/shared/RAM caps, audio latency, NVAPI driver, NGX path, Steam ID).
- **GoT state now:** it gets past the first ~20 s into a loading burst (~5 GB RSS, 1800% CPU), then still ends with FAST_FAIL 2 after one remaining `std::locale` C++ exception (timing-dependent; it does not happen under API tracing). Crashpad's `NtSuspendProcess` is unimplemented (only matters for crash dumps). Next: why the locale throws intermittently (possibly a thread-safety issue in a locale API), and what still corrupts the cookie in the catch path.

## RE8 performance vs Proton (2026-11-09, evening) — root push makes the GPU the limit; Beer's GPU work is ~1.55x Proton's

Same spot (outdoors, RT off, V-Sync off, 2560x1440):

| | fps | GPU busy | power | GPU ms/frame |
|---|---|---|---|---|
| Beer default (descriptor sets) | 73 | 57% | 156 W | ~7.8 |
| Beer `BEER_BD12_ROOT_PUSH=1` | **114** | 98-99% | ~255 W | ~8.7 |
| Proton 10 (vkd3d-proton) | **130** | 73% | ~195 W | ~5.6 |

- **Default mode is CPU-bound** in descriptor resolution: ~2700 resolve calls per frame, 1.3 s per 2 s window, resolve-cache hit=0. **Root push + descriptor buffers** removes that (resolve 8 ms per window) and RE8 renders correctly with it (user-checked). Its first launch recompiles every pipeline (new layouts, cache miss: a big stall); later launches are smooth. **Next decision: make root push the default** after RE9/PRAGMATA/Onimusha validation (plan step 3).
- **Remaining gap is GPU efficiency:** nvidia-smi dmon shows SM ~99% and memory ~27%, so Beer is shader-bound. Image layouts were checked and are correct.
- **New diagnostic `BEER_BD12_GPU_PROF=1`** (`bd12_gpuprof.c`): a timestamp before every draw/dispatch/copy/clear and at list end. Each interval is charged to the operation that follows, and the top 20 per 2 s window print as `[GPU PROF]` with kind and shader hash. It costs ~25% fps while on. First breakdown (85 fps with the profiler; log `/mnt/hdd2/beer-trace/re8-gpuprof-1.log`):
  - compute dominates: `dispatch 9d5ff13c1f8f7f` 11.3% (1 per frame, ~1.3 ms!), `27d3a4cced850d` 8.6% (~290 per frame), `11a615bd91a96d` 6.6% and `786a5affccee8e` 5.9% (21 per frame), `d3fc615794e337`/`4143b562873f0a` 3.8% each (~150 per frame), then `draw 52391a3788303d` 2.9% (1 per frame, fullscreen) and indirect indexed draws.
  - Next: dump these shaders (`BEER_DUMP_SHADERS`), look at what they do and how vkd3d-shader translated them (loops, typed UAV loads, structured-buffer access through texel buffers, root-push indirection), and compare with vkd3d-proton's translation of the same DXBC.
- Proton note: the user's RE8 Steam shortcut pointed at the old `/run/media/...` mount; the drive is now at `/mnt/56A4064AA4062CD5`, and the user fixed the shortcut.

## Beast of Reincarnation bring-up (2026-11-09) — UE5, Steam wrapper: now runs at 60 fps (visual check pending)

Launch `BeastOfReincarnation/Binaries/Win64/BeastOfReincarnation-Win64-Shipping.exe BeastOfReincarnation`.
Each step below was a separate stop, in order. All fixes are generic.
1. **Hang at 0% CPU, early: "steam_api64.dll rejected DLL_PROCESS_ATTACH".** The steam_api64 wrapper (`.dll` + `.rne` + `steam_emu.ini`, the same kind as RE4's) resolves its own imports by name and refuses to attach on the first NULL. Missing: `GenerateConsoleCtrlEvent` (fails with ERROR_INVALID_HANDLE, no console) and `CreateIconFromResourceEx` (like CreateIconFromResource: unsupported, returns 0). How to find: API-trace the lines between "loaded steam_api64" and "process attach", and look for the last "export not found".
2. **"Pure virtual function being called" LowLevelFatalError ~40 s after D3D12 device creation.** The cause was a *failed delay-load*: Windows raises an exception for it, UE does not catch it, and UE's crash handler then dies with the pure-virtual error. Two causes:
   - `libxess.dll` lives in the XeSS plugin folder, which UE registers with `SetDllDirectoryW`, and Beer's SetDllDirectory was a no-op. It is now implemented: one directory, searched right after the application directory; NULL/"" clears it.
   - `XINPUT1_4.dll` imported by ordinal #2. Added xinput1_4/xinput1_3 to `ORDINAL_DLLS` in tools/gen_module_exports.py and registered XInputGetCapabilities/XInputEnable by name.
   **Rule of thumb: any `[IMPL] delay-load failed:` line before a UE fatal error is the real cause.**
3. **glibc "double free or corruption (out)" in `translate_fresh`.** vkd3d-shader rejected a SM5 vertex shader writing SV_RenderTargetArrayIndex ("target environment does not support decoration Layer"). Its failed compile frees `spirv.code` without clearing it, and Beer then freed it again.
   - The free is now guarded by `result >= 0`.
   - The translator passes a `vkd3d_shader_spirv_target_info` with `EXT_VIEWPORT_INDEX_LAYER`, and the device enables `shaderOutputLayer`/`shaderOutputViewportIndex`.
   - Found with the new abort handler (below), then reproduced offline: dump with `BEER_DUMP_SHADERS`, and run a harness over the blobs on 12 threads with `-fsanitize=address`.
4. **Stall after the opening frames: `delay-load failed: MFPlat.DLL!MFTEnumEx`.** Implemented MFTEnumEx/MFTEnum as succeeding with an empty list (Beer registers no MFTs). The game then kept running.
5. **Frame rate decayed 180 → 35 → 12 fps within a minute; the RHI submission thread was busy in `vkCreateSemaphore`.** Cause: **ID3D12Object::SetPrivateData was a no-op and GetPrivateData always returned NOT_FOUND.**
   - Unreal caches a fence per object behind a private GUID: GetPrivateData, and on a miss CreateFence + SetPrivateData (seen in the dumped exe near 0x142dd7a20). So every lookup made a new fence, about 80 per frame, and none was ever retired.
   - Its completion loop then walked an ever-longer list (87M GetCompletedValue calls in 36 s).
   - Fix (`bd12_com.c`): real per-object private data. Set stores a copy and empty data removes; SetPrivateDataInterface references BD12 objects; Get handles size query, DXGI_ERROR_MORE_DATA and copy; entries are freed on final release.
   - Result: live fences steady at 17, steady 60 fps (vsync). The game writes `Saved/Config/Windows/GameUserSettings.ini` and `SaveGames/borSaveDataConfig.sav`.
   - Diagnostics added: the profiler line now has `fences-live= released= (release-calls= completed-calls=)`. `BEER_FENCE_DIAGNOSTICS` also logs a fence polled 100000x and samples GetCompletedValue every 1M calls with the caller.
   - **Rule of thumb: when a count of live objects grows without bound, check whether the engine caches through Get/SetPrivateData.**
- Open: the control-socket screenshot does not save for this game (10-bit R10G10B10A2 swapchain; the post pass that takes screenshots apparently does not run on its present path), and `xwd` cannot read the Vulkan window either. Visual state is unverified.
- **New general diagnostic:** host SIGABRT prints `[ABORT]` frames (module + offset; resolve with addr2line). backtrace() is primed in main.

## FH6 status (2026-11-09, later): "Self-protection failed. Error code: 4" is a broken OnlineFix.ini, not Beer

- OnlineFix's anti-tamper prologue completes normally under Beer: it unprotects and reprotects its sections, reported old protections are correct, then SystemBasicInformation, process and thread basic info, a per-CPU affinity loop, and a restore. The error comes later in its DllMain, right after it reads `OnlineFix.ini` and probes its AppData stats files, with no further API calls.
- The install's `OnlineFix.ini` (3334 bytes, modified 2026-09-10, link count 2) contains an unrelated text document instead of OnlineFix configuration. Public reports tie error 4 to a broken OnlineFix.ini, and the fix is a clean copy from the original archive. The file was left untouched; the user needs to restore it.
- Generic fixes made on the way:
  - VirtualQuery reports pages of loaded images as MEM_IMAGE, with AllocationBase = image base, AllocationProtect = PAGE_EXECUTE_WRITECOPY, and the region clamped to the image end (`beer_virtual_set_image_lookup`, unit test in win32_virtual_memory_test.c).
  - The syscall trace (`BEER_SYSCALL_DIAGNOSTICS=1`) now prints NtProtectVirtualMemory base/size/old and hex of query results and affinity arguments.
  - `BEER_DUMP_IMAGE_MODULE=<dll>` dumps a guest DLL instead of the exe.
- Noted, not changed: Beer reports Linux PIDs/TIDs. On Windows they are multiples of 4, and the main thread's TID differs from the PID; protectors may check this.

## FH6 status (2026-11-09)

Launched as `forzahorizon6.exe` from `/mnt/746A40B26A4072C2/Games/Forza Horizon 6` (default prefix). The install is
an OnlineFix copy: a `winmm.dll` proxy loads the DLLs named in `dlllist.txt` (`OnlineFix64.dll`).
- Since Nov 1: the game's protector now hooks Beer's `KiUserExceptionDispatcher`. In one run it raised and handled
  22 illegal-instruction (0xC000001D) exceptions through the hook, then resumed a zeroed context (RIP/RSP 0) and
  crashed. Its direct syscalls use correct Windows-19045 numbers (0x50 NtProtectVirtualMemory, 0x28/0x37 for a
  `\KnownDlls\ntdll.dll` mapping). Start-up paths vary between runs.
- **Event Log API added** (win32_advapi_misc.inc): RegisterEventSourceA/W, DeregisterEventSource, ReportEventA/W,
  OpenEventLogA/W, CloseEventLog, GetNumberOfEventLogRecords (a log sink; handles 0x38000000..). FH6 resolved
  RegisterEventSourceW by walking advapi32's export table and raised a hard error when it was absent.
- **Current stop:** inside `LoadLibraryW("OnlineFix64.dll")` (proxy winmm.dll+0x4673), a message box "Self-protection
  failed. Error code: 4", right after four NtProtectVirtualMemory calls (PAGE_EXECUTE_READ / PAGE_READONLY). The
  process then idles (OpenSSL entropy calls, no device). This is OnlineFix's own integrity check, not the game's.
- Investigation of "error 4" (2026-11-09):
  - No failing API precedes it: between its last file checks and the message the main thread makes no calls.
    It is decided in-process.
  - Its preceding steps: SystemBasicInformation, process/thread basic info, a per-CPU affinity loop (affinity
    is real in Beer), protect toggles 0x20/0x2, `\KnownDlls\ntdll.dll` map/unmap. Beer serves that section as
    a byte copy of the live module (raw = RVA), and Beer's Nt* exports already carry full Windows syscall stubs,
    so a plain ntdll-diff or stub-shape check should pass.
  - The caller (onlinefix64+0x7dc691) is virtualized/obfuscated code. Getting the exact condition needs
    instruction-level tracing.
  - Diagnostic added: `BEER_DUMP_AT_MESSAGEBOX=<dir>` writes the MessageBoxA caller's code and the guest stack.

## Stellar Blade: Crashpad handler runs; past the splash via a per-HWND window table (2026-11-08, night)

Launched as `SB/Binaries/Win64/SB-Win64-Shipping.exe SB` (the `SB.exe` launcher exits right away). All uncommitted.

**Fixes (all generic Windows contracts)**
- **Cross-process handle inheritance (`CreateProcess(bInheritHandles=TRUE)`):** the child no longer gets
  ERROR_NOT_SUPPORTED.
  - Handles marked inheritable (security attributes, `SetHandleInformation`, `DuplicateHandle`, `OpenProcess`) go
    to the child at the same values.
  - Events move to a shared memfd page with cross-process futex waits; files and pipes pass as descriptors (a pipe
    server also passes its listening socket); process handles pass as a pid.
  - The list travels in `BEER_INHERITED_HANDLES`; `beer_inherit_install()` in win32_process.inc rebuilds it in the
    child before the program starts.
- **Handle values below 0x80000000:** semaphores 0x31…, mutexes 0x32…, threads 0x33…, IOCP 0x34…, processes
  0x35…, snapshots 0x36…, window station 0x37000000. Windows code round-trips handles through `int`; Crashpad's
  checked `HandleToInt` int3'd on 0xD1000000. The window station also collided with the first process handle.
- **`OpenProcess` on the caller's own pid:** returns a real handle (it can be inherited), not 0x7FF0.
- **`GetFileInformationByHandleEx`:** real FileBasicInfo, FileStandardInfo and FileNameInfo (it was a zero-fill).
  crs-handler rebuilds the pipe name from the inherited pipe handle with FileNameInfo.
- **Suspended threads:** the stack is reserved at `CreateThread`. `Get/SetThreadContext` work before the first
  resume, and `TerminateThread` on a never-started thread ends it. crs-client uses a suspended thread's stack as a
  buffer: Rsp=0 gave a write to -0x80000.
- **`TransactNamedPipe`:** added (write, then read). Crashpad's client registers with the handler through it; the
  missing call marked the handler launch failed, which terminated with 0xFFFF7001.
- **`GetProcAddress` by ordinal:** resolves through the Windows ordinal table (win32_module_exports.h) for every
  Beer module. Added d3d12.dll ordinals 95–102. UE looks up `D3D12CreateDevice` as ordinal 101; NULL produced the
  "DX12 is not supported" message box.
- **`IIDFromString`, `CLSIDFromString`:** implemented. The stub left the IID as garbage.
- `tests/native_loader_contract_test.c`: inheritance is now accepted; a missing exe fails with
  PROCESS_INFORMATION zeroed (`make test-native-loader` passes).

**Later fixes (2026-11-09):**
- `SetCursorPos` clamps to the screen and the ClipCursor rect, as Windows does. UE's start-up
  SetCursorPos(CW_USEDEFAULT) parked the virtual pointer at INT_MIN; hover works now.
- `ActivateAudioInterfaceAsync` (mmdevapi ordinal 17) added in audio/wasapi_compat.c. The focus-change audio
  reinitialisation delay-loaded it, failed, and Crashpad ended the game. mmdevapi is in the generator's
  `ORDINAL_DLLS`.
- Shared (inherited) events no longer unmap their page on close; `shared_event_wait` snapshots the page. This
  fixed crs-handler's SIGSEGV in a registered wait.
- The user's Proton save was copied in. Under Beer, UE saves in `SB/Binaries/Win64/SB/Saved` (next to the exe),
  under Proton in `AppData/Local/SB/Saved`; same SteamID folder 76561197960285355. Open question: why Beer differs
  (known-folder lookup?).
- **Pipeline cache file fixed (bd12_device.c):** there was one `pipelines-<vendor>-<device>-<driver>.bin` shared by
  every game, and it was refused at load once it was >= 256 MB. SB's grew past that, so the next session started
  empty and its save replaced the file with ~2 MB. Now: one file per program
  (`...-<exe name>.bin`, from `BEER_GUEST_EXE`, which the loader sets), no read limit, and full saves at most once a
  minute while compiling (was every 20 s).
- Translation disk cache (`BEER_SHADER_DISK_CACHE`, d3d12_shader_translator.c) exists but is opt-in. It covers
  only the non-root-signature path, and its build key includes the loader binary's mtime, so every rebuild
  invalidates it. Candidate for default-on with a translator-source key (coordinating with the WWM session, which
  owns that file).
- **Translation disk cache on by default** (d3d12_shader_translator.c): `BEER_SHADER_DISK_CACHE=0` disables it.
  The root-signature (`_rs`) path is cached too, keyed by the root layout. Build key = hash of the translator
  sources (Makefile `BEER_TRANSLATOR_SOURCE_KEY`), not the loader binary. DISK_CACHE_VERSION 2.
- **Result:** SB second launch: 0 shaders translated, 225 MB per-game pipeline cache loaded, all 25k PSOs created
  within 30 s of start (was ~90-120 s); the "compiling shaders" screen now shows for ~2 s. (It still appears
  briefly; check whether Windows/Proton skips it entirely.)
- ~~TODO (user request): "Compiling shaders" shows on every launch~~ (fixed by the two items above) (faster after the first). Find what the
  game's check reads: ID3D12PipelineLibrary Serialize/LoadPipeline persistence, GetCachedBlob placeholder, or a
  driver/GPU signature. Fix so it shows only on the first launch, as on Windows.

**Status:** the D3D12 device, queues and a 2560x1440 swapchain are created; the run was stopped while loading.
Still open / new:
- `RegisterWaitForSingleObject` / `UnregisterWait(Ex)` were added (repeat until unregistered, or
  WT_EXECUTEONLYONCE; slice-polled waits). Untested in a game yet.
- `XAudio2Create` is missing in the xaudio2_9 module.
- **WIC added** (`platform/win32_wic.inc`): `CLSID_WICImagingFactory(2)` with CreateDecoderFromFilename (BMP:
  1/4/8/16/24/32-bit), GetFrame, CreateFormatConverter, CopyPixels (32bpp BGR/BGRA/PBGRA/RGBA/PRGBA, 24bpp
  BGR/RGB). UE's splash thread used the factory without checking CoCreateInstance and hit an access violation;
  Crashpad then reported it (once RegisterWait worked) and killed the game. Splash.bmp 720x370 now loads.
- **Window table added (loader.c "Window table"):** every CreateWindowEx gets its own HWND (0xD0000001, 2, ...)
  with its own window procedure (from its class), owner thread, styles, rect and user data. The native XWayland
  surface belongs to the newest top-level window; FAKE_HWND now names that window. PostMessage goes to the
  window's owner thread, and DispatchMessage/SendMessage/DefWindowProc/DestroyWindow/IsWindow/ShowWindow/window
  longs/rects work per HWND. PostQuitMessage now posts to the calling thread. Message-only windows (HWND_MESSAGE)
  get no surface. RegisterClass no longer replaces the live window's procedure (g_last_class_proc).
  Stellar Blade now gets past the splash: main window 0xd0000002, ~26.6k shaders, steady at 7.8 GB.
- Window table follow-up (2026-11-09): owned windows (not WS_CHILD, parent = a live window) are surfaceless and
  never take the native surface; WWM's 1x1 helper popup took it and the swapchain went 30x30. Fallback
  `BEER_SINGLE_WINDOW=1` restores the one-native-window model. Possible next step: let the native surface follow
  the swapchain's target window.
- RegisterWaitForSingleObject objects are reference-counted: the wait thread freed the mutex while UnregisterWaitEx
  was still in pthread_mutex_unlock (glibc "futex facility returned an unexpected error code", seen once in WWM).
- Sync-object slot reuse (2026-11-09): events, semaphores and Win32 mutexes keep their pthread mutex/condvar
  for the life of the slot (initialised once). CloseHandle wakes waiters instead of pthread_*_destroy, and reuse
  no longer memsets and re-inits. A waiter inside pthread_cond_timedwait on a closed or reused slot (registered
  waits, WaitForSingleObject racing CloseHandle) made glibc abort with "futex facility returned an unexpected
  error code" (WWM, twice).
- d3d12 ordinals now come from `tools/gen_module_exports.py` (`ORDINAL_DLLS` += d3d12). A regeneration had
  dropped the hand-added entries. Also added StringFromCLSID/StringFromIID, and RaiseException logs MSVC
  delay-load failures (DLL!name).
- **Previous blocker (fixed by the window table): Beer's single-HWND window model.** Every window is FAKE_HWND, and posted messages go to the
  one window thread. UE creates "SplashScreenGuard" and "SplashScreen" windows; the splash runs a GetMessage loop
  on its own thread. Hide() does `PostMessageW(splash, WM_DESTROY)` then `WaitForSingleObject(splash thread,
  INFINITE)`. The message never reaches the splash thread, so the main thread hangs. Needs a real window table:
  per-HWND class/wndproc/owner thread/native surface, with PostMessage/SendMessage/DestroyWindow routed by HWND.
- **BD12 pipeline memory (2026-11-09):**
  - *Shared layouts* (bd12_graphics.c `bd12_shared_set_layout` / `bd12_shared_pipeline_layout`): identical
    descriptor-set layouts and pipeline layouts are one device-owned Vulkan object, as vkd3d-proton shares them per
    root signature. Before, there was one pair per graphics/compute pipeline. The descriptor-set cache keys on the
    layout plus the full write contents, so sharing is safe.
  - *Default = keep every compiled pipeline* (Windows behaviour). *Opt-in `BEER_BD12_RELEASE_PIPELINES=1`*:
    compile at create to warm the VkPipelineCache, destroy the VkPipeline, keep the description (interned
    shaders), and rebuild from the cache on first bind. Measured with release: Stellar Blade 7.8 -> 6.1 GB (peak
    6.47); WWM >9 GB OOM -> 7.6 GB, title 150-400 fps (WWM session).
  - `make test-d3d12v` fails to link (bd12_descriptor_alive, bd12_dxgi_to_vk undefined): its source list is out
    of date, not related to this work.
- **Peer finding (WWM session), BD12 memory:** `compile_at_create()` keeps every PSO as a live VkPipeline
  (~110 KB of driver memory each; WWM: 19.9k PSOs = 2.1 GB, OOM at 9 GB). Option: compile at create to warm the
  pipeline cache, then destroy the VkPipeline and rebuild on first bind, or default to lazy. This is likely
  also RE9's ~1.6 GB per-pipeline overhead.

## Where Winds Meet: Steam login ticket, NetEase agreement dialog renders (2026-11-09, 03:30)

**Login (Steam Web API ticket).** Pressing Start showed "please check your network settings". The SDK
(ntunisdksteam) calls `ISteamUser::GetAuthTicketForWebApi`, which was not implemented.
- `steam/provider.c` now issues it like an auth session ticket, following SteamKit2: ticket type 5 in the session
  block, identity registered as `server_secret = "str:<identity>\0"`, padded to 2560 bytes.
- The loader delivers `GetTicketForWebApiResponse_t` (callback 168).
- Two bugs found on the way: the callback queue capped events at 256 bytes, and posted callbacks never went
  through `Steam_BGetCallback`, so games with Valve's real steam_api64 never saw them.
- Crash after the ticket: USER32 `CharNextW`/`CharPrevW`/... were stubs returning NULL, and
  `NtUniSdkProtocol.dll` walks its XML with them.

**Agreement dialog** (`NtUniSdkProtocol.dll`, a duilib window plus a layered drop-shadow window):
- **Secondary windows.** Windows without the native surface get ARGB override-redirect X11 surfaces
  (`xwayland_surface_*`):
  - layered windows via `UpdateLayeredWindow`/`Indirect`;
  - ordinary popups via per-window GDI canvases (`BeginPaint`/`GetDC` → `EndPaint`/`ReleaseDC`).
  
  A popup that never paints gets no surface. Pointer input is routed to the popup's thread.
- **Window messages.** `SetWindowPos`/`MoveWindow` on such windows send `WM_WINDOWPOSCHANGING`/`CHANGED`, which
  `DefWindowProc` turns into `WM_MOVE`/`WM_SIZE`. `WM_PAINT` is queued on show/size/invalidate. `GetUpdateRect`,
  `ValidateRect`, `UpdateWindow`, `InvalidateRgn` and `RedrawWindow` now work for them.
- **Window relations.** `GetParent` (was a NULL stub; the shadow then measured `GetWindowRect(NULL)` on garbage and
  crashed intermittently), `GetWindow` and `GetAncestor` now come from the window table.
- **GDI+** (`platform/win32_gdiplus.c`, new): the 40-function subset duilib uses. Several functions used to fall
  into the generic stub, which returns 0 = Ok, so nothing was drawn and the dialog came out white.
- **Result:** the dialog renders its Decline / I Agree buttons. The agreement text area is still blank, and the
  user is testing clicks by hand. Enter on the dialog declines, and the game exits.
- **Diagnostics:** `BEER_DUMP_POPUPS=<dir>` writes popup content as PPM; `BEER_WINDOW_DIAGNOSTICS=1`.

**After "I Agree".** Clicking it works, and the game then starts the Discord SDK (`discord_partner_sdk.dll`, Rust).
- **Abort:** Rust's std aborts (`STATUS_FATAL_APP_EXIT`) when `bcryptprimitives!ProcessPrng` is missing.
  `ProcessPrng` (getrandom), `GetHostNameW`, `SetWinEventHook`/`UnhookWinEvent` and
  `PowerRegister/UnregisterSuspendResumeNotification` are now implemented. `bcryptprimitives` was added to
  tools/gen_module_exports.py.
- **/GS cookie failure:** next came one stack-cookie failure in a function that calls `ConnectEx` and then kernel32
  `GetLastError` (expecting 997). Beer kept Winsock's error separate from the Win32 last error.
  - Aliasing the two made the loading screen hang (idle CPU). Beer's internals reset `g_last_error` between a
    Winsock failure and the guest's `WSAGetLastError`.
  - Now all 147 Winsock error sites call `beer_wsa_set_error()`: `WSAGetLastError` keeps its own value, and non-zero
    errors are mirrored into `g_last_error`.
- **Result:** with that, a 290 s run reaches the title video with the Discord SDK loaded, with no crash or hang. The
  cookie failure did not recur, but it is not proven fixed.

**ARM64** (apk branch method: NDK clang, aarch64-linux-android30, syntax only):
- New and changed platform files: 0 errors.
- To fix before an apk merge: `win32_crypt32.inc` includes OpenSSL (my ROOT store; the APK has no OpenSSL).
  `pthread_cancel` (TerminateThread) and the two `shm_open` calls in `win32_advapi_misc.inc` don't exist in bionic.
  Both are older, from commit 79c57fa (2026-11-07). Needed: a signal-based thread stop, and `memfd_create`.

## Where Winds Meet: title video plays (2026-11-09, 01:20)

The title background was black. The game's FFmpeg-based player logs to
`<prefix>/drive_c/Users/Player/AppData/Roaming/CC/logs/playersdk/CCVideoPlayer64.log`, which is very useful.
- Every `avformat_open_input` on `cc:videores|...ResourcesNN.mpk$off$size` failed with tag `CPRT`.
- `ccplayer/ccprotocal.dll` (the FFmpeg "cc:" protocol) prefixes its own folder to the handler name only when
  SHLWAPI `PathIsRelativeW` says the name is relative. Beer's stub returned FALSE, so it loaded
  `Win64r\videores.dll` instead of `Win64r\ccplayer\videores.dll`.
- **Fix:** `PathIsRelativeA/W` and `PathIsDirectoryA/W` implemented (win32_missing_exports.inc).
- The rain/character login loop now plays at 60 fps. Hardware decoding fails (`init d3d11 hw ret -2`: no
  ID3D11VideoDevice), and the player falls back to software decoding, which works.
- **New diagnostics:** explicit-path `LoadLibrary` failures now log the path (they were silent).
  `BEER_MODULE_LOG=1` logs `GetModuleHandleEx(FROM_ADDRESS)` and `GetModuleFileNameW`.
- **Memory:** WWM with BD12's default (keep all pipelines) got kernel-OOM-killed at 8.3 GB on the first launch
  with its new per-game pipeline cache. `BEER_BD12_RELEASE_PIPELINES=1` peaked at 8.2 GB, then settled at 6.3 GB.
- Cursor confirmed visible and working by the user.

## Where Winds Meet: title screen; cursor and stuck-key fixes (2026-11-09, early)

DX12 WWM reaches the title screen ("Start" / "Exit Game") at 150–400 fps.
- With abhi-41's `BEER_BD12_RELEASE_PIPELINES=1` (warm the VkPipelineCache, release, rebuild on first bind):
  7.6 GB. The default keeps all pipelines again, as Windows does.

**Cursor:**
- **Old rule removed:** `xwayland_backend.c apply_cursor_locked()` hid the host cursor in every fullscreen window
  (commit 42a9289, for RE8), so WWM's system cursor vanished on entering the window. It's now opt-in:
  `BEER_HIDE_FULLSCREEN_CURSOR=1`.
- **The real RE8 bug:** in loader.c, the default `WM_SETCURSOR` handling forced the cursor visible and
  `SetCursor` showed it for any non-NULL handle, both ignoring the `ShowCursor` display count. RE8's
  `ShowCursor(FALSE)` was undone on the next mouse move: the stuck arrow.
- Now all paths use `beer_apply_cursor_visibility()`, which is Win32's rule: count ≥ 0 and cursor ≠ NULL.
- Verified with `BEER_INPUT_DIAGNOSTICS` (the "[X11] host cursor" lines): RE8 and RE9 end hidden after
  `ShowCursor(0) -> -1`.

**Stuck Alt (needs a hand test):**
- WWM reads the keyboard through raw input with `RIDEV_INPUTSINK`. After an Alt-Tab, X sends the Alt release to
  the other window, so the game kept Alt held, and Enter/Space read as Alt+Enter/Alt+Space.
- On native focus-out, loader.c `beer_release_held_keys_on_focus_out()` now sends raw-input and DirectInput
  key-ups for every held key, as the physical release would on Windows.

**Also:**
- `HidD_GetIndexedString` added (was looked up 16,909 times).
- The WMI unimplemented-method log prints the caller's call bytes.
- The intermittent OpenSSL crash at `0x144bc21e9` didn't reproduce in 4 runs. `BEER_CRASH_RANGES` stays armed.

## Where Winds Meet: DX12 reaches the login video; first-run PSO warm-up hits the 9 GB cap (2026-11-08, night)

Game moved to `/mnt/hdd1/Beer-Steam/common/Where Winds Meet` (ext4). Tested with `--commandline-dx12-control=1`.
All uncommitted.

**Fixes**
- **Module table (loader.c `MAX_GUEST_DLLS` 32 → 256):** WWM loads ~20 Streamline/DLSS plugins (`sl.*`, `nvngx_*`).
  The table filled up, so `dxil.dll`/`dxcompiler.dll` then failed with "not found". A full table is now logged.
- **`lstrlenW`:** was missing, so the splash video player (`mliveccplayer64.dll`) got 0 from a stub, then a host
  `munmap_chunk(): invalid pointer` abort.
- **`SHGetMalloc`:** was missing. `pharos.dll` (NetEase network SDK) called `IMalloc::Free` through an uninitialised
  pointer. Now returns the CoGetMalloc task allocator.
- **Shader translation cache (`d3d12_shader_translator.c`):** now a 16k-bucket hash table, keyed by the caller's
  FNV hash plus an independent content hash plus the size. It no longer keeps a copy of every DXIL source (WWM:
  262 MB). Translation runs outside `g_lock`: lookup, translate, insert, first one wins. `dxil_translate()` locks
  only around `load_library()`; dxil-spirv converts concurrently with per-thread allocator contexts. Before this,
  every PSO thread queued behind one translation. The 12k-shader warm-up now finishes in ~60 s instead of ~85 s.

**Where it stands:** splash → patch → hotfix → `play video Video/login_loop_201.mp4` (the login screen video).
Then the first-run warm-up creates ~19.5k PSOs from ~12k shaders, and RSS reaches the 9 GB scope limit. The
process stalls under MemoryHigh, or systemd-oomd kills it. The screen stays dark grey (#191919) during warm-up.

**Memory at ~85 s (9.1 GB RSS)**, from `BEER_DUMP_MEMORY` and an LD_PRELOAD caller-tagging malloc tracker:

| Owner | Size |
|---|---|
| NVIDIA driver (`libnvidia-glcore`) malloc, compiled pipelines | ~2.15 GB |
| Guest VirtualAlloc pages (the game's own allocators) | ~3 GB RSS (5.2–6.2 GB reserved) |
| Guest HeapAlloc (host malloc) | 776 MB in 3.6M blocks |
| Beer's per-block tracking entries for those | 137 MB |
| SPIR-V kept by the translation cache | ~506 MB |
| PSO objects | ~100 MB |
| Driver mappings (`/dev/nvidiactl`) | ~0.5 GB |

`BEER_PIPELINE_CACHE_OFF=1` (new diagnostic: no VkPipelineCache) saves only ~200–300 MB, so the persisted cache
isn't the problem.

**The 2.1 GB of driver memory comes from compile-at-create, not a leak.**
- With `BEER_BD12_PIPELIB_LOG=1`: WWM does LoadPipeline miss → CreatePipelineState → StorePipeline for 19,894
  PSOs and keeps nearly all of them alive (fewer than 2,000 `pso_free`).
- Because WWM offers a pipeline library, `compile_at_create()` (bd12_com_list.c) turns every PSO into a live
  VkPipeline, about 110 KB of NVIDIA-driver malloc each.
- With `BEER_BD12_COMPILE_AT_CREATE=0`: RSS plateaus at **6.9 GB** instead of passing 9 GB, only 84 shaders are
  translated, and the game still reaches the login video. On the second run the library loads: 19,863 load hits.
- Policy is abhi-41's (BD12). Suggested: compile at create to warm the disk VkPipelineCache, then destroy the
  VkPipeline and rebuild it on first bind from the cache; or default to lazy.
- That run then hit the known intermittent crash in the game's static OpenSSL at `0x144bc21e9`: `sk_num` on a
  pointer whose low 32 bits are zero (`0x7ffc00000000`). This is now the next WWM blocker.

**The post-warm-up "stall" is not a hang.**
- From 60–90 s the cgroup shows no throttling and ~0.2 cores of CPU.
- A stack dump shows the main thread idle in GQCS on its own task port, and a loader thread inside `pread64`:
  the game is streaming assets from the HDD.
- Memory then grows again and reaches MemoryHigh. In one run the *kernel* OOM killer fired at an 8 GB peak,
  because the whole machine ran out: 4 GB swap full, ~6.7 GB used by browser, VS Code and Steam.
- BD12 already destroys its VkShaderModules after pipeline creation. The driver's ~2 GB is the compiled pipelines
  for the PSOs the game keeps alive, and Windows drivers hold those too.

**Next**
- Possible reductions: drop retained SPIR-V after pipeline creation (reload from the disk cache); store HeapAlloc
  sizes without a separate malloc'd entry per block.
- The game may simply need more than 9 GB on first run. Ask before raising the cap.

## SRW-lock memory leak fixed; DX12 Ultimate work for RE9 (2026-11-08, evening)

All uncommitted, on RE9Compat.

- **Leak (all games):** each Windows SRW lock got a host object in a fresh 4 KB `mmap` page, stored in the guest
  word. SRW locks are never destroyed on Windows, so every freed object leaked its page. RE9 leaked ~12 MB/s on an
  idle title screen. Condition variables used a fixed 16384-slot table, never freed. Both are now futex words with
  no host allocation (loader.c `srw_*` and `cv_*`).
  - RE9 title, libraries off: 2.8 → 4.6 GB in 150 s before the fix; 3.03 GB flat after. Proton: 3.2 GB.
  - Found with an `LD_PRELOAD` mmap tracer grouped by call site, plus `addr2line`.
- **Pipeline libraries default on** (`BEER_D3D12_PIPELINE_LIBRARY=0` turns them off). With the leak fixed, RE9 peaks
  at 5.8 GB during the up-front compile of 40k pipelines, then holds 4.6 GB. Per-pipeline overhead is about 40 KB
  more than vkd3d-proton.
- **Windows contracts fixed:**
  - `HKLM\...\Windows NT\CurrentVersion` and `DirectX` keys (Win10 22H2/19045). Without them RE9 built its
    DX12U mesh pipelines with no shaders.
  - SetupAPI lists the display adapter. The driver key has `HardwareInformation.qwMemorySize`, which fixed RE9's
    "0 GB VRAM". The registry gained `REG_QWORD`/`REG_BINARY`.
  - CfgMgr32 device IDs for the adapter.
- **BD12:**
  - VRS tier 2 (`BEER_BD12_VRS=1`).
  - Mesh/amplification shaders (`BEER_BD12_MESH=1`): pipelines, `DispatchMesh`, indirect `DISPATCH_MESH`, and
    task/mesh stages in the mirror set and in barriers.
  - Pipeline-stream types 24-28.
  - `CreateCommandList` with List1..6 IIDs.
  - Vulkan `shaderDrawParameters`, `shaderSubgroupExtendedTypes` and `samplerFilterMinmax` enabled.
- **Opt-in, untested:** multi-queue (`BEER_BD12_MULTI_QUEUE=1`). Each D3D12 queue type gets its own VkQueue lane,
  with per-lane retire timelines.
- **Still open (RE9 DX12U path):** RE9's GPU culling (cs `7f7ad36a…`) passes only 25 meshlets, so 14 of 15
  `DispatchMesh` argument records have X = 0.
  - Verified correct: the mesh pipelines, the dispatches and the argument shader.
  - Ruled out: sync, DirectStorage GPU decompression, SSBO vs texel buffers, root-push vs legacy.
  - RenderDoc captures need more than 9 GB.
- **Diagnostics added:**
  - `BEER_REG_MISS_LOG`, `BEER_READ_FAIL_LOG`, `BEER_DSTORAGE_CPU`, `BEER_DXIL_FORCE_SSBO`;
  - `BEER_FAKE_OPTIONS7=mesh|feedback`;
  - mesh dispatch trace and argument capture in traced frames;
  - shader dumps now also write the source `.dxil`.
- **ARM64 note:** `slist_swap` (cmpxchg16b inline asm, not from this work) has no ARM64 path.

## Where Winds Meet: DX12 mode runs (first-run shader compile); renderer fixes (2026-11-08, 17:45)

DX12 is selected by Steam's launch entry "Where Winds Meet(DirectX12)": `--commandline-dx12-control=1`
(=0 is DX11). The manager's Steam sync stores only one launch entry. Fixes in this round, all uncommitted:
- D3D12CreateDevice(ppDevice == NULL) is a support check: it now returns S_FALSE. It used to return E_INVALIDARG,
  so the game always fell back to DX11. Feature levels above 12_2 fail; every call is logged as `[D3D12]`.
- CoGetMalloc (IMalloc on the CoTaskMem heap, vtable through beer_guest_com_entry) is new. dxil.dll's DllMain
  read through the NULL IMalloc the old stub left.
- ID3D12PipelineState::GetCachedBlob returns a small Beer blob instead of E_NOTIMPL with NULL; the game used it
  unchecked. As CachedPSO it is ignored. beer_d3d_blob_create() lives in graphics/d3d12/d3d12_api.c.
- resolve_windows_host_path: an lstat fast path for the exact spelling, and per-component exact checks before any
  directory scan. Every CreateFile used to scan each directory of the path (slow on fuseblk NTFS while the game
  streams assets under its own lock).
- HeapAlloc size table: 256 lock stripes instead of one global mutex, and its getenv switches are read once (8
  shader-compiler threads queued on it).
- D3D11On12CreateDevice still returns E_NOTIMPL (now logged once).

DX12 state: the patch completes and the D3D12 device and swapchain come up. Shaders translate ([DXIL] lines), then
the game does its first-run shader compile with dxcompiler on 8 threads (IMalloc Alloc/Free, HeapAlloc). Frames
nearly stop during that phase (~2500 at 70 s and ~2500 at 135 s) and RSS climbs to 5.5 GB. Screenshots are uniform
dark grey (#191919) in both DX11 and DX12 mode, even during the splash video. Not yet investigated: it may be the
real output or the screenshot path.
Unverified: whether the striped heap lock helps. The build broke on another session's in-progress edit
(graphics/d3d12/d3d12_dxil_translator.c:662, `out->spirv` is uint8_t*) before it could be tested.

## Where Winds Meet: patch stall fixed (lost IOCP completions); now past shader warm-up (2026-11-08, evening)

All uncommitted on RE9Compat. RE9 was checked after these changes: 69 s, 25149 frames, no crash.

Fixed:
- Patch-stage stall (~35% of runs; frames stopped, no further stage). The game's Boost.Asio io_context shutdown waits
  in GetQueuedCompletionStatus until every started overlapped operation has posted its packet. closesocket skipped
  any socket operation the async thread was attempting at that moment (`busy`), then dropped the port association
  and closed the fd, so that operation's completion found no port and was lost: shutdown hung forever.
  `wsa_async_cancel_ex(..., settle=1)` now waits for in-flight attempts before closing. Completion-port queues also
  grow instead of silently dropping packets past 8192 (`Iocp.capacity`), and a post to a closed port is ignored.
  8/8 runs passed after the fix, against ~35% stalls before.
  How it was found: SIGUSR1 dumps at a fixed time in good and stalled runs, compared. Only the stalled run had the main
  thread in GQCS at rva 0x2abaad (asio shutdown drain) and an asio thread in SleepEx(INFINITE) at 0x2abdef (win_thread
  waiting for join's APC). `[STACKS]` now prints the Windows tid, cv/waiter state, WFMO handles and outstanding I/O
  per port.
- LoadLibrary of a DLL that is neither on disk nor a Windows/Beer module now fails with error 126, instead of
  returning a fake module. The game probes icuuc72..49 and later called the NULL u_cleanup of the fake module it
  got. The allowed names are Wine's DLL list (platform/win32_system_dll_names.h, generated by
  tools/gen_system_dll_names.py) plus System32 DLLs Wine lacks and the vendor modules Beer implements (nvapi64 etc.;
  list in `beer_module_may_be_faked`). `BEER_FAKE_ANY_DLL=1` restores the old behaviour for diagnosis. Module names
  without an extension get ".dll" appended (lowercase_dll_basename), as Windows does; "kernel32" used to get a fake.
- Missing kernel32 functions filled in: GetLogicalDriveStringsA (an unresolved import slot was called with (0,0) at exe
  0x14d5b490d), QueryDosDeviceA, K32EnumProcesses/EnumProcesses, K32EnumDeviceDrivers,
  K32GetDeviceDriverFileNameA/W, SetProcessPreferredUILanguages, FlsGetValue2.
- crypt32 system stores: CertOpenSystemStoreA/W, CertOpenStore with CERT_STORE_PROV_SYSTEM_A/W,
  CertEnumCertificatesInStore, CertDuplicateCertificateContext, CertGetIntendedKeyUsage and CertGetEnhancedKeyUsage
  (a curl/OpenSSL native-CA loader). ROOT is filled from the host CA bundle (SSL_CERT_FILE, the usual distro
  bundles, or Android's /system/etc/security/cacerts); other stores open empty.

Current state: patching completes, hotfix loads, then audio, screen, shader warm-up and a WMI Win32_VideoController
query run. What is on screen after that has not been checked yet.

Open:
- An intermittent crash in the game's static OpenSSL at exe 0x144bc21e9 (OPENSSL_sk_num-like: `if (!p) return -1;
  return *(int*)p`) with p = 0x7ffd00000000, a pointer whose low half is zero. It comes from the caller's
  [rsp+0xb0] at 0x144c48bdc, which sits next to a 0x382-byte buffer, so certificate DER parsing. The same crash
  happened before the cert-store work. Ruled out: heap zeroing (BEER_HEAP_ZERO=1). One 200 s run passed it.
- "[WMI] unimplemented method called from 0x1402eaf90" after the Win32_VideoController query.

## Where Winds Meet: patch completes, reaches the game UI load; intermittent stall at patch start (2026-11-08, later)

All uncommitted on RE9Compat. RE9 was not re-checked after this round; re-check before committing, since the BD12 3D-view and lock changes are shared code.

Progress this round:
- A good run completes the in-game patch: PreCheck, grey info, LoadMpk, MD5, PatchList, Check, then Download.
  It downloaded the 432 MB repair patch at about 9 MB/s, then Delete, Compact, Finish and "Stage Finished!". After
  that came the login video, hotfix and UI loading (the map_pic list), with WASAPI audio open.
- BD11 Map of DYNAMIC (non-staging) textures (graphics/d3d11v/bd11_ctx.c): a per-subresource CPU copy
  (`B11Texture.map_shadow`) is returned with the tight row and depth pitch; Unmap uploads it through ctx_update,
  which works on both immediate and deferred contexts. Map used to fail and the game wrote through NULL, then crashed.
- BD12 views of 3D images (graphics/d3d12v/bd12_image.c bd12_image_view_swizzled): a 2D or 2D-array view of a 3D
  image addresses depth slices as layers. The old code bounded layers at 1, so RTVs on slices 1..N of a
  160x90x80 volume failed: 330 "view creation failed (kind 6)" messages. View failures now print the
  format, dimension and texture description.
- NormalizeString / IsNormalizedString (kernel32 and normaliz.dll) are new. The game probes icuuc72..49 and then
  calls normaliz!NormalizeString without a NULL check; Beer crashed at RIP=0. Text below U+0300 is returned
  unchanged; other text goes through the host GLib g_utf8_normalize (dlopen), or is returned unchanged without it.
  Note: LoadLibrary of unknown DLLs such as icuuc72.dll returns a fake module, where Windows would fail. Not
  changed (it affects other games); ask before changing.
- LockFileEx on read-only handles: Linux needs a writable descriptor for a write lock (EBADF otherwise). Windows
  grants exclusive locks on any handle. SQLite takes an exclusive lock on PENDING_BYTE (0x40000000) even to read,
  so read-only SqlSnapshot connections failed ("database is locked", then "files are corrupted, restart").
  Now a handle whose descriptor isn't O_RDWR keeps all its locks on a private O_RDWR reopen via /proc/self/fd
  (`g_fh_lock_fd`, closed in fh_close). Verified: no lock failures after the fix.
- Diagnostics added:
  - `BEER_LOCK_DIAGNOSTICS` (every byte-range lock).
  - `BEER_TIMER_DIAGNOSTICS` (SetWaitableTimer/Cancel plus timer-thread fire/sleep).
  - `BEER_WAIT_TRACE_RVA=<exe rva>` (every WaitForSingleObject returning there).
  - `BEER_APC_DIAGNOSTICS`.
  - BEER_NET_DIAGNOSTICS now tracks TLS record framing per socket ("needs N more").
  - IOCP diagnostics print the port index, tid and caller rva.
  - The SIGUSR1 `[STACKS]` dump now names each thread's current API, the GQCS port, and the WaitForMultipleObjects
    handles with event state.
  - `BEER_NO_DIALOGS=default` answers suppressed dialogs with their default button. `=1` answers cancel, which
    made the game refuse its repair download and TerminateProcess.

Open issue: an intermittent stall in roughly 40% of runs, right after "start patch" and the second
swapchain creation (sometimes after stage_fetch_grey_info instead). Frames stop (259 frames at about 17 s, then
0 fps). No stage logs follow.
- Ruled out: the main thread is fine. It idles in GetQueuedCompletionStatus on its IOCP (port 8) and keeps getting the 100 ms
  tick, which comes from waitable timer 0x6000000d. A worker thread waits on that timer and posts key=1 from rva 0x2cdcda.
- Ruled out: Beer's timer thread keeps firing, and IOCP posts and dequeues are balanced.
- Ruled out: APCs are rare (3-4) and none are lost.
- Ruled out: no lock failures after the fix.
- Still unknown: what the stage machine waits for. Diagnostics that log a lot hide the stall (lock logging gave
  7/7 good runs before the fix), so it is timing-sensitive.
- Candidate: the thread in SleepEx(INFINITE, alertable) at exe rva 0x2abdef. Its last wait was the 1 ms periodic
  timer 0x60000041, armed with SetWaitableTimer(due=1 absolute, period=1) from rva 0x2ab957.
- BEER_API_TRACE is unusable here: with tracing on, a C++ exception (0xe06d7363) goes unhandled, because the trace
  wrapper breaks unwinding.
- Next: compare per-thread wait states between a stalled and a good run at the same point. Find which thread
  normally presents the splash video and what it waits on at the stall.

Side effects of testing: SIGKILLing runs mid-write damages the game's patch data. The game then asks to
re-download about 400 MB ("Local files corruption detected"), and answering cancel terminates it. Use
`BEER_NO_DIALOGS=default` so the repair proceeds. Still unimplemented and seen in logs: GetFinalPathNameByHandleW
(stub returns 0), CertOpenSystemStoreA (returns NULL), OpenMutexW stub, HidD_GetIndexedString,
GetAddrInfoExW, FlsGetValue2, ConvertStringSecurityDescriptorToSecurityDescriptorW, UuidToStringW.
Renderer choice: WWM supports both DX11 and DX12 and normally asks at startup which to use. All runs so far used
the Steam launch argument `--commandline-dx12-control=0`. No choice dialog appeared, and the game ran on
BD11, so that argument presumably selects DX11 without asking (not verified). The DX12 path is untested under Beer.
To try it, launch without that argument (or with another value) and answer the dialog; the BD12 path is then
exercised.
Test tooling (scratchpad): run70.sh (bounded run), stallrun.sh (SIGUSR1 dump on stall), stallprobe.sh (plus fps
probes), sym.py (symbolises [TDUMP] guest frames).

## Where Winds Meet (Steam 3564740): protection, patcher, HTTPS; stalls in the in-game patch stage (2026-11-08)

Exe: `.../Beer-Steam/common/Where Winds Meet/Engine/Binaries/Win64r/wwm.exe --commandline-dx12-control=0`,
prefix steam-3564740, official Steam mode. Everything below is uncommitted on RE9Compat. RE9 was re-checked after
each round and still renders.

Where it is now: the game passes the Themida protection and the admin check, loads all its DLLs, opens its window,
presents through Vulkan, and runs the launcher patcher end to end. That covers HTTPS through the game's own TLS
over Beer's overlapped sockets, and the SQLite patch DB. It then goes fullscreen, starts "Video/Splash_en.mp4"
(its own player; there are no MF calls), runs unisdk init and the in-game patch stages. At about 1540 frames it
stops presenting (0 fps, 0% CPU) after `Stage stage_fetch_grey_info`. The main thread is blocked in
GetQueuedCompletionStatus(INFINITE) at exe RVA 0x2ab503. IOCP posts and dequeues are balanced.
The grey-info socket (0x109) shows a TLS handshake and about 4.6 KB received, then an idle recv, which looks like
keep-alive. Still open: which component should wake the main thread. Next: a BEER_THREAD_DUMP_AT dump at the
stall, and a check of the threads waiting on thread handle 0xb2000082 and on handle 0xa0000001 (30 s waits).
Wine is not a valid oracle past the patcher: under Wine WWM ends at a blank window (no Steam environment).

Fixes:
- Manager: Steam launch options go to a new `game_args` field passed after the exe; they used to go before it, as
  loader options. Child CreateProcess forwards only loader `--` options.
- Startup: `init_steam_fake()` runs before DLL initialisation. DllMain runs for DLLs loaded through the
  guest-hooked VFS path.
- Themida "debugger detected": NtQueryInformationProcess(ProcessDebugObjectHandle) is called with
  ReturnLength == the buffer. Windows writes the data first and ReturnLength last. The output pointers are probed
  like ProbeForWrite (STATUS_DATATYPE_MISALIGNMENT / ACCESS_VIOLATION).
  ProcessInstrumentationCallback (NtSetInformationProcess 40) is accepted and invoked on syscall-trap return
  (R10 = return rip). The TEB is 2 pages with more Windows fields; the PEB is filled further (TlsBitmap,
  CriticalSectionTimeout, heaps, ImageSubsystem, SessionId).
- Export tables: the protector resolves imports by walking export tables, so synthetic and compat modules now
  publish the names Beer implements. The list is `platform/win32_module_exports.h`, generated by
  `tools/gen_module_exports.py` from Wine's PE DLLs, with the real ordinal layout for oleaut32 and ws2_32 (socket
  used to land on shutdown).
  Diagnostics: `BEER_EXTRA_EXPORTS=dll!Name,dll!#N` (logging stubs, never a default; in
  platform/beer_extra_exports.inc) and `BEER_NO_DIALOGS=1` (no message boxes, for unattended discovery loops).
- About 300 Win32 functions in platform/win32_missing_exports.inc. Several placeholders that returned 0 were
  replaced with real implementations: SafeArray, VARIANT (platform/win32_variant.c, which needs SSE), VirtualAllocEx
  and friends, SID/ACL/CheckTokenMembership, mmio/joy/waveIn, SHGet*Location/PIDL, CM_* and others.
  CheckTokenMembership(Administrators) is TRUE only when the manifest requests requireAdministrator or
  highestAvailable.
- msvcrt.dll imports bind to the bundled UCRT (thunks to `__stdio_common_*`), for d3dcompiler.
- SLIST on the real 16-byte header (cmpxchg16b). The IDXGIAdapter1 IID bytes were wrong and are fixed.
  MAX_STUBS raised from 8192 to 32768.
- SSPI/Schannel: platform/win32_schannel.c over dlopen'd libssl, with InitSecurityInterfaceA/W tables (curl's
  Schannel backend).
- Winsock:
  - WSAStartup is process-wide.
  - Non-blocking connect returns WSAEWOULDBLOCK.
  - SO_*/IPPROTO option translation; SO_UPDATE_CONNECT_CONTEXT is accepted with a NULL value (Boost.Asio).
  - WSAPoll and WSAEventSelect/WSAEnumNetworkEvents.
  - An overlapped socket engine: WSASend/WSARecv pending, ConnectEx/DisconnectEx via WSAIoctl
    SIO_GET_EXTENSION_FUNCTION_POINTER, IOCP association, CancelIoEx, WSAGetOverlappedResult.
    `BEER_NET_DIAGNOSTICS` traces it.
- Files: WriteFile honours OVERLAPPED offsets. Ignoring them corrupted the SQLite Patch.mpkdb, and the bad copy was
  renamed to .beer-corrupt. LockFileEx/UnlockFileEx use OFD locks (the stub caused SQLITE_BUSY).
- NtQuerySystemTime and RtlTimeToSecondsSince1970/1980 (missing ones crashed).
- APCs: QueueUserAPC/NtQueueApcThread/NtTestAlert run a per-thread queue. SleepEx, WaitFor*Ex,
  MsgWaitForMultipleObjectsEx and alertable NtDelayExecution deliver APCs and return WAIT_IO_COMPLETION; they
  poll in 10 ms slices. MsgWaitForMultipleObjectsEx had its arguments in the wrong order. A missing QueueUserAPC
  hung a thread join at shutdown of the splash stage.

Unsupported or placeholders: fibers, AcceptEx, ReadDirectoryChangesW, GDI+ drawing, MF pipelines, WSARecv
completion routines, OpenMutexW, CertOpenSystemStoreA (returns NULL), GetAddrInfoExW, HidD_GetIndexedString.

Don't retry: Wine-style ntdll stubs with KUSER SystemCall=1 and a dispatcher at 0x7ffe1000. They crash RE9 after
its TLS callbacks.
Testing: always bound runs with `timeout -s KILL` and `pkill -KILL -f '[B]eer/loader --audio'`. The process comm
is "exe", so `pkill -x loader` misses it. Run one game at a time, under the 9G cap.

## Taskbar icons: PNG icon images and largest-first fallback (2026-11-01)

Chained Together, Sekiro and Stellar Blade showed no taskbar icon (RE8/RE4/PRAGMATA did). pe_load_application_icon
picked the largest RT_ICON entry and decoded it only as a DIB; modern exes store the 256x256 image as PNG (CT: five
DIB sizes + PNG 256; Sekiro: a single PNG), so decoding failed and no smaller size was tried. Now entries are tried
largest-first and the first that decodes wins; platform/beer_icon_png.{h,c} decodes 8-bit non-interlaced PNG (grey,
grey+alpha, RGB, RGBA, palette+tRNS, all row filters) with zlib. Test platform/beer_icon_png_test.c in test-input;
real CT and Sekiro icons decode (256x256). User confirmed CT and Sekiro icons appear.

## Steam online, phase 1: lobbies (MMS) through the session provider (2026-11-01)

How CT's OnlineFix copy works on Windows (checked): OnlineFix.ini RealAppId=2567870, FakeAppId=480 - the game talks
to the user's running Steam client as Spacewar (480); lobbies, invites and P2P use that account under app 480.
Beer now does what the Steam client does for that session:
- Persona: SteamAPI_Init (Valve steam_api64 via onlinefix) failed because SteamMatchMaking009,
  SteamMatchMakingServers002 and SteamNetworking006 returned NULL -> Unreal used its Null subsystem (computer
  name). Networking/matchmaking/parties/game-search now get an offline object (every slot 0) when not backed.
- Provider (steam/provider.c, cm.c): routing_appid (CMsgProtoBufHeader field 3) on routed requests; ops
  mms_request / mms_send (only EMsg 6601-6627, only for owned apps - 480 is owned), games_played
  (ClientGamesPlayedWithDataBlob 5410, cleared when the game's connection closes), ClientChangeStatus Online when
  a game starts (friends see "playing", can join); unsolicited MMS messages broadcast as mms_event.
  game_session (identity only) is now answered for unowned apps; tickets stay ownership-gated.
- Session client: dynamic request lines, keeps mms_event lines, non-blocking event poll (trylock).
- platform/beer_steam_mms.{h,c}: lobby list/create/join/leave, lobby + member data (binary KeyValues), chat,
  game server, owner, invites; async calls + SteamAPICallCompleted_t; Win64 callback layouts (503-513, 703).
  Unit test (fake transport, ASan/UBSan) in make test-steam. Live test against Steam: created a 480 lobby, set
  data, found it with a filtered list, received LobbyEnter/LobbyDataUpdate/call completions, left.
- Loader (platform/win32_steam_matchmaking.inc): ISteamMatchmaking009 (38 slots, hidden-pointer CSteamID
  returns), Steam_BGetCallback / FreeLastCallback / GetAPICallResult deliver it to Valve's steam_api64,
  ISteamUtils call results, facade RunCallbacks/RegisterCallResult, ISteamFriends::GetFriendPersonaName from
  lobby members. Started at ConnectToGlobalUser / SteamAPI_Init in official mode.
Not yet: joinable flag on the wire (local only), lobby invites received (LobbyInvite_t), friends list/presence
(ISteamFriends counts), and phase 2 transport: CT requests SteamNetworkingSockets012 + SteamNetworkingUtils004
(Steam Datagram Relay), still the offline object. Logs: /tmp/beer-ct-mms.log.

## Chained Together — mouse works: menu, settings and window mode (2026-11-01)

User-confirmed: hover and clicks work on the 2D UI and the 3D menu buttons; the settings menu applies borderless
fullscreen and it is preserved. Generic contracts fixed, in the order they surfaced (each was blocking on its own):
1. Window position: real ConfigureNotify x/y is relative to the WM frame -> translated to root (see entry below);
   GetWindowRect origin includes the frame; creation-time WM_MOVE carries the client origin, not the outer corner.
2. ClientToScreen / MapWindowPoints were stubs returning 0 -> real (inverse of ScreenToClient).
3. WindowFromPoint was a stub returning 0 (Slate's IsCursorDirectlyOverSlateWindow) -> window vs desktop by
   window rect; SetCapture/GetCapture/ReleaseCapture keep real capture state (GetCapture was a 0 stub).
4. GetWindowInfo was a generic zero stub -> WINDOWINFO from the window/client rects, styles, borders.
5. GDI regions were all stubs (FWindowsWindow::IsPointInWindow = PtInRegion on CreateRectRgn/RoundRectRgn):
   win32_gdi.c now has region objects (rect, round rect/ellipse, CombineRgn AND/OR/XOR/DIFF/COPY trees,
   PtInRegion, OffsetRgn, GetRgnBox, SetRectRgn, SetWindowRgn takes ownership; GetObjectType = OBJ_REGION).
   Standalone ASan/UBSan test passed (scratch, not yet in the Makefile).
6. GetRawInputDeviceInfo accepted 0x2000000e instead of RIDI_DEVICENAME (0x20000007): Unreal's
   QueryConnectedMice counted no mouse, IsMouseAttached() was false and every cursor->world click/hover trace was
   skipped (2D UMG still worked - the split that identified it).
Text: A8_UNORM SRVs now sample (0,0,0,R) via a per-view Vulkan swizzle (bd12_image_view_swizzled,
bd12_dxgi_view_swizzle; BD11 and D3D12 SRV paths; UAVs stay identity) - UI text was solid blocks.
Known tooling bug: with BEER_API_TRACE, a delay-load RaiseException (0xc06d007f) cannot unwind past the traced
thunk (frame 1 pc=0xb), the guest handler never runs and CT calls NULL - avoid API trace for CT.
Validation: `make -o test-native-loader test-input` and `make test-ki-dispatcher` pass; Sekiro 90 s gate (own
prefix) ~60 fps, no crash; RE8 last passed before the input changes. Logs: /tmp/beer-ct-manual{2,5,7,8,9}.log.

## Chained Together — mouse position: window origin was frame-relative (2026-11-01)

Clicks and keys did reach CT (WM_LBUTTONDOWN taken, SetCapture/ReleaseCapture, WM_KEYDOWN Esc), but Unreal's UI
never hit anything. Manual clicks at client 3,2 / 632,468 were at screen 643,399 / 1272,865 (client origin
640,397), while Beer reported the window at 25,62: a real ConfigureNotify of a reparented window carries the
position inside the WM frame, and Beer stored it as the screen position (GetWindowRect, ScreenToClient, WM_MOVE)
against root-coordinate GetCursorPos - a ~615,335 px offset.
Fixes: non-synthetic ConfigureNotify positions are translated to root (XTranslateCoordinates; synthetic ones are
already root per ICCCM); GetWindowRect's origin now subtracts the frame (it was the client origin with an outer
size); ClientToScreen and MapWindowPoints are real (they were stubs returning 0 with the point unchanged).
Window size was fine (1264x682 = client of the 1280x720 the game requested). RE8 75 s gate passes.
Logs: /tmp/beer-ct-manual.log, /tmp/beer-ct-manual2.log.

## Chained Together — frames reach the window; window mode is the game's own (2026-11-01)

The window stayed empty although BD11 frames were correct: `beer_present_bd12_image` accepted only DXGI 28/29
(RGBA8) and 87/88 (BGRA8) back buffers and returned 0 for anything else, silently. CT's flip-model back buffer is
24 (R10G10B10A2_UNORM). Format 24 now takes the blit path (vkCmdBlitImage converts to the swapchain format; like
BGRA it bypasses the optional post filter); other formats log once `[PRESENT] ... not presentable yet`.
BD11 FPS now reports present time (27-42 ms/s); throughput dropped from ~13 to ~6.5-11 fps once presenting.

Window frame: CT creates its window with WS_OVERLAPPEDWINDOW (0xCF0000), goes borderless fullscreen 2560x1440, then
its own settings code issues `setres 1280x720` windowed and restores the overlapped style - Beer mirrors those
requests (decorated, resizable, maximize). Not from GameUserSettings.ini (experiment with 2560x1440 saved, then
restored byte-identical): same switch. CT's V_SaveGame (Saved/SaveGames/Save.sav, created on the first successful
Beer run) is the likely source; GetDisplayModeList is never called. Changing Window Mode in the game's settings menu
is the expected way to get borderless fullscreen. RE8 75 s gate passes. Logs: /tmp/beer-ct-pres.log, /tmp/beer-ct-ini.log.

## Chained Together — main menu renders (BD11 DispatchIndirect was never executed) (2026-11-01)

The black window was not a lighting or present problem: lighting produced a normal HDR scene (mean ~0.35), but
the tonemapper sampled a 1264x684 R11G11B10F texture that nothing wrote. Tracing showed Unreal binding it as CS
UAV u0 (with u1/u2) and unbinding it four times with no dispatch in between: those were DispatchIndirect calls,
and `do_dispatch_any` returned early on `!x || !y || !z`, which is always true for the indirect path (counts
come from the GPU buffer). Every ID3D11DeviceContext::DispatchIndirect in BD11 was silently dropped. Fix: the
zero-group check applies only to direct dispatches.

Result: CT shows its full main menu (scene, logo, buttons) at ~13.5 fps on UHD 770. Remaining visible defect:
small UI text strings (bottom centre/left/right) render as solid white blocks — glyph atlas sampling is next.
Ruled out on the way: base-pass depth (GREATER_EQUAL, coverage normal), invariant position (already applied),
copies (none in the frame), ID3D11DeviceContext1 (QI refused, not used).
New BD11 trace output (only with BEER_BD11_TRACE=<frame>): CS SRV inputs and UAV resources, image-less UAVs,
CSSetUnorderedAccessViews calls (with BEER_BD11_TRACE_CS), PS UAVs, and SRV bind flags / NO-IMAGE.
RE8 75 s gate passes. Frames: ~/.cache/beer-ct-frames-20261101d. Logs: /tmp/beer-ct-cs6.log, /tmp/beer-ct-di.log.

## Chained Together — renders (13 fps, black screen with text drawn as solid blocks) (2026-11-01)

Starting point: after BD11 device creation the shipping child sat in Unreal's "Platform Initialization" scope
forever (Sleep(33) loop). Fixed generic contracts, in order of discovery:
1. **System-directory LoadLibrary vs an app-local same-name DLL.** The app-local `winmm.dll` proxy calls
   `LoadLibraryW("C:\Windows\System32\winmm.dll")`; Beer returned the proxy itself (base-name match), so its
   forwarders called themselves. `dll_name_to_handle_in(..., system_only=1)` skips application-local guest images
   for System32 paths of Windows runtime DLLs (both A/W paths); API-set and preloaded system modules unchanged.
2. **SetupDiGetClassDevsExA/W** were unimplemented (generic stub returned 0, a non-INVALID_HANDLE_VALUE handle).
   Now the same empty local device set as SetupDiGetClassDevsW; remote machine / foreign set / reserved fail with
   INVALID_HANDLE_VALUE.
3. **Display adapter driver keys**: `Control\Class\{4d36e968-...}\0000` and the `Control\Video\{BEER0001...}\0000`
   key named by EnumDisplayDevices' DeviceKey now hold DriverDesc (= DXGI description), ProviderName (vendor),
   MatchingDeviceId (PCI id) and DriverVersion = the UMD version DXGI CheckInterfaceSupport already reports
   (single definition `BEER_UMD_VERSION_*`). Seeded lazily on first access below `Control`. CT does not open these
   keys in the current path; kept as a consistency contract (its Intel driver-version parse of an empty
   GRHIAdapterInternalDriverVersion no longer appears first).
4. **BD11 CreateInputLayout with zero elements** (descriptors may be NULL) is valid D3D11; Unreal binds an
   empty layout for SV_VertexID-only vertex shaders. BD11 returned E_INVALIDARG -> UE LowLevelFatalError in
   D3D11Util.cpp:236, then a teardown crash in the event pool (lock cmpxchg on NULL) and exit 0xC0000005.
Diagnostic: `BEER_BD11_DUMP_PRESENT` now also dumps R10G10B10A2 (format 24) back buffers.

Result: CT creates its swap chain (2560x1440 windowed, then 1264x682), compiles new pipelines and presents at
~13 fps on UHD 770 for the full 150 s, no fatal. Present dumps (#100..#1600) show a black screen with three
short text runs (bottom centre, bottom-left, bottom-right) drawn as solid rectangles: glyph-atlas sampling (alpha
or format) is the next BD11 suspect. Also seen: `HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion` is absent from
Beer's registry; GetSystemPowerStatus, LoadCursorFromFileW, GetFinalPathNameByHandleW, OleInitialize are stubs.

Validation: `make -o test-native-loader test-input` passes (native-loader still stops at the known CreateProcess
assertion); `make test-d3d11` does not link (pre-existing missing beer_control_inject_key / beer_guest_module_info).
RE8 75 s gate: BD12 ready, presenter up, no crash. Logs: /tmp/beer-ct-winmm.log, /tmp/beer-ct-il.log,
/tmp/beer-ct-frames3.log, /tmp/beer-re8-after-ct-winmm.log; frames in ~/.cache/beer-ct-frames-20261101c.

## Chained Together — SteamUtils language contract clears onlinefix fault (2026-11-01)

The first real post-attach failure was isolated before changing callback or event behavior. `onlinefix64.dll`
completed `DLL_PROCESS_ATTACH`, obtained `SteamUtils010`, then faulted at module RVA `0x51e03` while executing
an internal byte-string scan with both the string base (`RDX`) and index (`RBX`) equal to zero. Unreal's later
60-second event waits were crash-report fallout, not a Steam-ready event.

The missing generic contract was `ISteamUtils010::GetSteamUILanguage`: Beer left slot 23 as the default
NULL-return function. The method is pointer-returning and requires a stable language string. Slot 23 now returns
Beer's existing stable `"english"` string, and the interface contract test asserts the native slot number. No
callback was fabricated, no event was forced, and no executable-specific condition was added.

Result: the null string fault is gone. A 150-second capped CT run completes onlinefix attach and SteamAPI init,
then reaches DXGI, creates BD12 on Intel UHD 770, and reports a ready BD11 device without a fatal, rejected DLL,
or first-pass access violation. The run ended only at the external timeout. RE8 passed the exact-build 75-second
gate with ready BD12/BD11 devices and repeated 1920x1080/2560x1440 Vulkan swapchains; no fatal/device-loss path.

Validation: serial capped loader build, `platform/steam_interface_contract_test`, source diagnostics, and
`git diff --check` pass. Logs: `/tmp/beer-ct-steam-language-final.log`,
`/tmp/beer-re8-after-steam-language.log`.

## FH6 — Wow64PrepareForException, NtContinue syscall, mapped file names, GLOBALROOT paths (2026-11-01)

Supersedes the "KiUserExceptionDispatcher missing" boundary below: the export exists (commit 70b91f0).
Policy now has a "Test workloads" section: third-party-modified installs are valid workloads; fixes stay generic.

Evidence (read-only disassembly of the main exe): startup resolves six ntdll exports by XXH3 name hash
(KiUserExceptionDispatcher, Rtl{Add,Remove}VectoredExceptionHandler, DbgUiRemoteBreakin, RtlUserThreadStart,
RtlExitUserThread), follows jmp chains, then requires KiUserExceptionDispatcher to start with Windows' x64 shape
`cld; mov rax,[rip+Wow64PrepareForException]` and writes its handler into that ntdll variable. Beer's entry did not
have that shape, so it took a deliberate failure branch (junk bytes -> #GP at +0x535f2d8, the old "NULL access").
The handler then services scrambled function prologues (#UD) and resumes each through a raw `NtContinue` syscall.

Retained generic contracts:
- KiUserExceptionDispatcher entry = `cld; mov rax,[rip+Wow64PrepareForException]; test; jz; lea rcx,[rsp+4F0];
  mov rdx,rsp; call rax; jmp body` (31 bytes); body = previous dispatch stub. Body and the variable live in ntdll's
  private tail (`FAKE_PE_NTDLL_PRIVATE_RVA`, last two pages kept out of export stubs so a two-page VirtualProtect
  of the variable's page stays in the image). Faults are delivered through the entry when it is patched OR the
  variable is set. Test: `make test-ki-dispatcher` (unset/set variable, argument order, disp32 layout; O2 + ASan).
- NtContinue: raw SYSCALL path applies the CONTEXT into the signal frame by ContextFlags (CONTROL, INTEGER,
  FLOATING_POINT = FXSAVE bytes 0..415, keeping the kernel xstate marker); export path = restore without record.
  Debug registers are not applied (logged under BEER_EXCEPTION_DIAGNOSTICS). Test added to win32_syscall_test.c.
- NtQueryVirtualMemory class 2 (MemoryMappedFilenameInformation): UNICODE_STRING + `\Device\HarddiskVolumeN\...`
  for addresses in the exe or guest DLL images; STATUS_INVALID_ADDRESS otherwise, STATUS_BUFFER_OVERFLOW when short.
- `resolve_windows_host_path` accepts `\??\GLOBALROOT\Device\HarddiskVolumeN\x` and `\Device\HarddiskVolumeN\x`,
  using the same drive<->device map as QueryDosDevice (`beer_dos_drive_device`).

FH6 result: game installs its pre-handler (0x14546b989), opens and maps `Fanatec.Devices.bin`, flushes its image,
and services ~22 #UD exceptions via NtContinue into its trampoline page (0x14c3000xx). New stop: for the #UD at
+0x52eebac its decision routine (+0x5356b48) returns 0 and the pre-handler takes its own jmp-0 path (RIP=0, RSP=0).
The routine also recognises 0x80000003/0x80000004 (with CONTEXT Dr7) and 0xC0000096 at `f3 6c` call gates; why
this one is declined is not established. Open contract gaps seen: NtQuerySystemInformation(5) and an
NtQueryInformationFile class returning INVALID_INFO_CLASS; Beer maps #GP from privileged instructions
(in/ins/out/outs/hlt) to 0xC0000005 where Windows reports 0xC0000096. onlinefix64.dll still reports
"Initialization error 1". No guest bytes, branches or results were forced.

Validation: `make test-ki-dispatcher`; syscall test O2 + ASan/UBSan; `make -o test-native-loader test-input` all
pass; `test-native-loader` still stops at the known CreateProcess assertion (line 186, unrelated). RE8 75 s gate:
BD12 device ready, no crash/unhandled. Logs: /tmp/beer-fh6-wow64.log, /tmp/beer-fh6-globalroot.log,
/tmp/beer-fh6-ntcontinue2.log, /tmp/beer-re8-after-fh6-ki.log.

## Chained Together — new Steam session checked; integration/services missing (2026-11-01)

Checked root launcher and shipping image under
`/mnt/FE5007855007443D/Games/Chained Together`, with
`BEER_STEAM_API_MODE=official` and `SteamAppId=2567870`. Manager, provider and
loader Steam code were not edited; existing user changes were preserved.
No runtime fix was retained.

- The root launcher resolves the existing PathCanonicalizeW, PathCombineW and
  wsprintfW implementations, but displays the Microsoft Visual C++ Runtime
  prerequisite dialog and calls ExitProcess(9002), host status 42. Its strings
  name `SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64` and
  `vcruntime140_1.dll`. The shipping image imports MSVCP140, VCRUNTIME140,
  VCRUNTIME140_1 and UCRT API sets. No installed-runtime registry state was faked.
- The running provider socket answers a matched-ID `game_session` request for
  app 2567870 with `unknown op 'game_session'`: a running-provider protocol/version
  gap, NOT an ownership denial. The provider was not restarted; no account,
  token or ticket data was printed.
- The shipping image dynamically loads steam_api64.dll. Guest SteamAPI_Init
  follows Beer's steamclient64 interface path instead of the provider-opening
  impl_SteamAPI_Init. Official mode does not open the session on that path:
  cached SteamID is 0, with no successful provider-session log. The wording
  "from the signed-in session" is not proof of an authenticated session.
- It requests unavailable SteamMatchMakingServers002, SteamNetworking006 and
  SteamMatchMaking009, then releases the Steam user/pipe. The steamclient callback
  and API-call-result exports also lack working callback delivery. These are
  concrete Steam gaps; their contribution to the subsequent stall is not isolated.
- A 120-second shipping check and a rebuilt 75-second check with
  `BEER_STEAM_CLIENT_DLL=/dev/null` (disabling foreign Steam-client data mapping)
  reach graphics initialization and end only at timeout, status 124. The latter
  uses synthetic steamclient64, reaches BD12/BD11 on Intel UHD 770 and reproduces
  SteamID 0/missing interfaces. No title screen, gameplay, authenticated sharing
  or multiplayer success is established.

Other observed API omissions include SetDllDirectoryW, SetThreadErrorMode,
SetThreadGroupAffinity, SetCriticalSectionSpinCount, K32GetProcessMemoryInfo,
WinHTTP proxy queries and CertOpenSystemStoreW. These are not demonstrated causes
of the stall. No guest branch, prerequisite result, entitlement, interface
availability or GPU capability was forced.

Validation: latest loader rebuild and `make test-steam test-shell-strings` pass;
the session-client tests use a fake provider, not the running daemon.
`git diff --check` passes. Next requires an updated running provider, official
session opening on the dynamic Steam interface path, and genuine
matchmaking/networking/callback contracts. Deferred under the user's restriction
against changing manager/Steam code.

Logs: /tmp/beer-chained-official-check.log,
/tmp/beer-chained-launcher-official.log,
/tmp/beer-chained-official-no-host-client.log,
/tmp/beer-chained-build.log, /tmp/beer-chained-focused-tests.log.

## Native VEH interoperability added; remaining exception-entry export identified (2026-11-01)

The unresolved dynamic-export hash is now identified as
`KiUserExceptionDispatcher`: the guest's hash implementation is XXH3 with seed
zero (the 0x80 selector shares this path), and the standard hash of that name is
0x7ace80bfcb6b05f4. Earlier XXH3 comparisons only covered implemented names and
therefore did not identify this missing exception-entry export. Its caller walks
ntdll's exports and caches zero because Beer does not provide that entry point.
This is diagnostic evidence only, not a hash-based runtime compatibility rule.

`KiUserExceptionDispatcher` is not an ordinary Win64 function returning success.
A valid implementation needs an explicit CPU/ABI exception-entry contract and
guest context/frame continuation, including how guest-installed hooks observe
exception delivery. Publishing a zero-return stub, mimicking the specific bytes
this guest inspects, or filling the cached pointer would not implement that
contract. No such workaround was added. New architecture-specific assembly or
instruction emulation still requires explicit user confirmation under the policy.

Retained portable corrections:
- Export `RtlAddVectoredExceptionHandler` and `RtlRemoveVectoredExceptionHandler`
  from ntdll using the existing real handler registry, ordering and callback ABI.
  Native and Win32 entry points operate on the same handlers and opaque handles.
- Removal rejects unrelated pointers and interior-entry handles before touching
  atomic registry fields; the old pointer-range comparison was undefined for
  unrelated objects and did not reject unaligned interior pointers.
- Actual loader tests verify Win64 native calls, registration/removal across
  native/Win32 APIs, genuine callback delivery and native PE export visibility.
  Standalone malformed-handle tests pass optimized and ASan+UBSan; full
  test-input/native-loader/unwind/SEH tests pass, build and whitespace checks pass.
- FH6 remains at the same startup fault/exit 2 and dependency Initialization
  error 1; these portable aliases do not claim to implement the missing dispatcher.
  RE8 completed the final 75-second gate without logged crashes.

Logs: /tmp/beer-native-veh-build-tests.log, /tmp/beer-fh6-native-veh.log,
/tmp/beer-re8-native-veh.log. Next work requires a proper exception-entry backend,
not an executable-specific byte pattern or forced guest continuation.

## Generic VirtualQuery/commit contracts corrected (2026-11-01)

Independent VM tests reproduced another backend defect before the fix:
VirtualQuery of an interior page returned the earlier allocation/VMA base and
included pages preceding the requested address. According to
[VirtualQuery](https://learn.microsoft.com/en-us/windows/win32/api/memoryapi/nf-memoryapi-virtualquery),
BaseAddress is the requested page and RegionSize scans matching pages forward;
AllocationBase, not BaseAddress, identifies the original reservation. Corrected
both tracked VirtualAlloc allocations and fallback host-backed mapping queries.

Also corrected documented commit behavior:
- Return the page-rounded base for an unaligned commit, not the original pointer.
- Recommitting already committed pages preserves their existing data.
- Reject attempts to reserve an already reserved address, including reserve+commit.
- Reject nonnull commit-only addresses outside a tracked reservation instead of
  silently mmap'ing a new reservation. No requested feature is fabricated.

Validation: negative-control test failed the old backend; final O0/O2 and
ASan+UBSan VM tests pass for interior queries, mixed protections, reserved-page
queries, rounded commits, data preservation, duplicate reserve and commit after
release. Forced loader rebuild and full test-input (native ABI/syscall/unwind/SEH
included) pass. RE8 completed a 75-second gate without logged crashes;
PRAGMATA retains its ordinary Unsupported graphics card exit.

FH6 outcome is neutral: same original startup fault and safe exit 2, no cookie
fail-fast. Existing read-only crash-range diagnostics show its caller requesting
a cached dynamic-export pointer, receiving zero, and entering an unresolved code
path; its next branch inspects particular instruction bytes when a pointer exists.
The export/API identity has not been established. No cached value, guest branch,
code pattern, instruction length, or initialization result was forced. A debugger
attempt stalled inside the already failing bundled dependency and hit its bound;
that run is not additional startup-success evidence. Further changes need the
actual missing public API contract, not a synthetic code pattern to satisfy this
caller's inspection. User changes in loader.c were preserved and rebuilt.

Logs: /tmp/beer-vm-forward-final-tests.log, /tmp/beer-fh6-vm-forward.log,
/tmp/beer-fh6-startup-callers.log, /tmp/beer-fh6-resolver-trace.log,
/tmp/beer-re8-vm-forward.log, /tmp/beer-pragmata-vm-forward.log.

## Generic x64 prologue unwinding corrected; FH6 false cookie fail-fast removed (2026-11-01)

The new work is confined to the first-party unwind backend and standalone tests,
not executable-name/path/hash/RVA detection or guest instruction changes.

Evidence: read-only debugging showed the load-config cookie at runtime was
initialized, and the CRT also set its complement correctly. The first actual
fault was at the start of a function, before its prologue ran. Beer applied its
entire unwind record and invoked its GS language handler using an uninitialized
frame/cookie, producing the reported 0xc0000409 parameter-2 fail-fast. This was
an unwind-contract violation, not evidence to alter the cookie/check itself.
Relocations already run inside pe_load before cookie initialization; adding the
image delta to load-config pointers again would incorrectly double-relocate them.

Contract and implementation:
- Follow [Microsoft's x64 unwind procedure](https://learn.microsoft.com/en-us/cpp/build/exception-handling-x64?view=msvc-170):
  in a prologue, undo only operations whose CodeOffset has completed, then search
  the caller without invoking the incomplete frame's language handler.
- Skip whole multi-slot UNWIND_CODE operations, not individual operand slots.
  A frame register is used only after it is established; chained regions inherit
  their parent's existing frame and unwind earlier parent operations completely.
- Saved GP/XMM offsets in frame-pointer functions use the fixed allocation base,
  not a dynamically lowered RSP after alloca. Cyclic/excessive or malformed chains
  fail without modifying the input context rather than reporting guessed success.
- No new instruction decoder, instruction emulation, raw register access or
  assembly was added. This C metadata logic applies to every supported PE64
  function using the same unwind contract, including dynamic function tables.
  It is not a claim of support for every executable or every unwind version;
  unsupported versions and existing epilogue limitations remain separate work.

Independent validation:
- O0, O2 and ASan+UBSan unwind tests pass: each prologue boundary, partial FP
  setup, alloca, saved GP/XMM values, chained regions, truncated operands, cyclic
  records and unchanged-context failure. Synthetic SEH dispatch verifies that
  incomplete-frame handlers are not called but the valid caller handler runs.
- Updated two stale test expectations to the documented contract: HandlerType=0
  returns no handler, and EstablisherFrame is the function's fixed-frame base,
  not the caller return slot. Full make test-input, including native-loader,
  syscall, unwind and SEH tests, now passes (the earlier assertion is superseded).
- Final RE8 75-second gate reaches device/swapchains without logged crashes.
  PRAGMATA retains the Unsupported graphics card boundary and ordinary exit.
- FH6's false cookie fail-fast is gone. The original startup exception now walks
  five frames without a cookie failure, is declined by the guest top-level filter,
  and ends with host exit 2 at the unhandled fault. The loader refuses to guess a
  length for the unknown faulting instruction. The bundled dependency still
  reports Initialization error 1. No gameplay success is claimed, and no handler,
  security check, branch or dependency initialization result was forced.

Logs: /tmp/beer-fh6-cookie-debug-4.log, /tmp/beer-fh6-unwind-prolog.log,
/tmp/beer-unwind-chain-build-tests.log, /tmp/beer-re8-unwind-prolog.log,
/tmp/beer-pragmata-unwind-prolog.log. Further fixes need independent evidence of
the next Windows-contract violation; speculative instruction recovery is not an
acceptable substitute.

## FH6 — native service layout and execute-page access corrected (2026-11-01)

This supersedes the sparse-service boundary in the following entry.

Retained generic changes:
- The existing first-party native-service prefix (IDs 0x00–0x62) is now complete
  in synthetic ntdll. Known unsupported operations return NOT_IMPLEMENTED in
  both exported-call and direct-syscall paths. PE export names remain sorted;
  physical native stub addresses follow service IDs, with Nt/Zw aliases sharing
  the same address. Extensions are contiguous after this prefix, but their IDs
  are local Beer IDs, not asserted Windows service numbers beyond the catalog.
  All implemented/imported native names register before layout; unexpected
  registration growth during emission is rejected to prevent slot collisions.
- Added native Nt/ZwFlushInstructionCache for the current process, using the
  existing host cache abstraction and fence, with handle/overflow validation.
  Added Nt/ZwIsProcessInJob: no Windows job objects exist in Beer, so a null-job
  query for the current process returns STATUS_PROCESS_NOT_IN_JOB; unknown job
  or process handles return INVALID_HANDLE. Linux cgroups are not guest jobs.
- Debugger evidence showed the remaining startup read fault was inside a Linux
  `--xp` page. PAGE_EXECUTE now uses host read/execute access, matching conventional
  Windows x86 page-table effective access instead of Linux implicit execute-only
  pkeys. Per-page metadata preserves requested guest flags for VirtualQuery and
  old-protection outputs, including subranges, decommit/reserve and recommit.
  Commit/protect bounds and arithmetic are checked, and metadata updates use the
  allocation lock. This is not a guest patch or a capability/check override.

FH6 results: allocation and cache-flush missing-service failures are gone;
the previous three SIGSEGVs and emergency null-RIP continuation disappear.
The latest bounded run exits with a guest fail-fast: exception 0xc0000409,
parameter 2 (stack-cookie-check failure), followed by TerminateProcess (host
exit 9). This does not establish the cause of the failed cookie check. The
bundled dependency now reports Initialization error 1 and still rejects attach.
No gameplay/title screen is reached; no guest checks or failure paths were
patched, forced, or bypassed. Further work needs evidence for the first violated
contract, not a forced cookie value or dependency initialization result.

Validation:
- Actual loader ABI/heap/VM and synthetic-export tests pass, including every
  service address/ID and shared Nt/Zw alias; known unsupported calls fail honestly.
- VM tests pass optimized and ASan+UBSan: readable PAGE_EXECUTE with unchanged
  query flags, mixed-protection pages, old flags, overflow, reserved-page protect
  rejection, decommit and zero-filled recommit.
- Native syscall, renderer, CRT/entry, native section and other input prerequisite
  tests pass. D3D12 translator fixture remains absent, so its runtime test skips.
  Full test-input still stops at the pre-existing unwind_test.c:61 assertion.
- RE8 passes two 75-second gates (service layout, then final VM changes), reaching
  device/swapchains without logged SIGSEGV or unhandled exceptions. These are
  bounded gates, not a long gameplay soak.
- PRAGMATA still initializes BD12 and exits at its existing feature/GPU boundary;
  no gameplay success is claimed. Logs are under /tmp/beer-{fh6,re8,pragmata}-*.

## FH6 — native heaps/TLS corrected; native service-layout boundary remains (2026-11-01)

Retained generic Windows-contract corrections:
- Six native heap exports (`RtlCreateHeap`, `RtlAllocateHeap`,
  `RtlReAllocateHeap`, `RtlFreeHeap`, `RtlSizeHeap`, `RtlDestroyHeap`) are now
  implemented and automatically published by Beer's ntdll ownership rule.
  First-party `platform/win32_native_heap.{h,c}` provides distinct private heap
  identities, allocation ownership, alignment, zero-fill, size/reallocation and
  destruction. Kernel32 allocation calls accept these heaps too. Native calls
  interoperate with the existing process heap without accepting arbitrary handles
  or the legacy huge-request small-buffer fallback. Unsupported exception-generation
  flags and caller-supplied base/lock/parameter structures fail, not fake success.
- Static TLS uses each published DLL record's stable ordinal + 1 (slot zero is
  the executable), not the global DLL count after recursive import loading.
  FH6 now gives libhttpclient/playfabcore slots 14/13 and steam_api64/onlinefix64
  slots 19/18 respectively: the observed collisions are gone.
- Basic `Nt/ZwAllocateVirtualMemory` and `Nt/ZwFreeVirtualMemory` now exist,
  backed by Beer's tracked VM backend, with native in/out base and size,
  rounding and failure preservation. Only the current-process pseudo handle and
  zero ZeroBits are supported. Decommit now checks reservation ownership and
  bounds under the backend allocation lock, including Win32 callers, rather
  than protecting arbitrary host mappings.

Runtime advancement: FH6 passes the former null `RtlCreateHeap` call and
successfully creates a private heap and allocates its startup structures.
Read-only debugger inspection then found its service map had 26 entries and
contained `NtAllocateVirtualMemoryEx`, but not the absent basic allocation API.
After adding that API the direct syscall changes from `0xffffffff` to **0**.
The executable builds service IDs from the address-sorted native export subset;
the synthetic ntdll lays those exports out lexicographically, with missing
services. Its inferred allocation ordinal is therefore 0, while Beer's advertised
Windows-19045 allocation service is 0x18. Service 0 is not allocation and is
truthfully rejected. Subsequent guest faults remain at main RVAs 0x5497a6a,
0x548a242 and 0x548aad1, then the existing emergency continuation exits.
**A zero host exit status is not a game launch. No graphics device is reached.**

The bundled dependency still reports `Initialization error 3` and rejects
DLL_PROCESS_ATTACH. It was not patched or forced to initialize. Next work needs
a coherent first-party native export-address/service-ID layout, tested both for
stub readers and address-order enumeration; globally remapping service 0 to
allocation, adding foreign export inventories, or patching guest lookup code
would not be valid fixes. A speculative `strcpy_s` experiment was removed:
FH6 already imports the application's real UCRT implementation, and the experiment
did not change this native lookup failure.

Validation: forced capped loader rebuild; `make test-native-loader` (portable
heap/TLS tests plus actual Win64 loader-wrapper/dispatch/interoperability tests);
VM tests; native heap ASan/UBSan tests; renderer and CLI smoke pass. The
`test-d3d12` target's missing DXIL-translator link dependency was fixed; it now
builds but skips runtime translation when its fixture is absent. `make test-input`
passes the new contracts and the preceding existing tests, then stops at the
pre-existing unwind assertion; the full suite is not green. Two 75-second RE8
gates pass (the final one includes native VM/decommit changes), with ready
BD12/BD11, 2560x1440 swapchains, no guest SIGSEGV/device loss/fatal and termination
only by external timeout. No new x86 assembly, guest patch, GPU spoof or runtime
dependency was added.

Logs: `/tmp/beer-fh6-native-heaps.log`, `/tmp/beer-fh6-service-map-names.log`,
`/tmp/beer-fh6-native-vm.log`, `/tmp/beer-fh6-final-contracts.log`,
`/tmp/beer-fh6-test-input.log`, `/tmp/beer-fh6-regression-tests-2.log`,
`/tmp/beer-re8-native-vm-final.log`.

## FH6 — executable check (2026-11-01, not launching)

Checked the x86-64 PE32+ main executable at
`/mnt/746A40B26A4072C2/Games/Forza Horizon 6/forzahorizon6.exe` with the existing
loader, default prefix, Vulkan/auto presenter and FMOD, under a 120-second bound
and MemoryMax=6G / MemoryHigh=5500M / MemorySwapMax=1G. This was a check of the
main executable, not its separate package launcher. No runtime code was changed.

Startup maps the application dependencies and completes both executable TLS
callbacks, but does not reach a Vulkan/BD12 device or gameplay:
- The bundled `onlinefix64.dll` reports `Initialization error 3` through
  NtRaiseHardError and returns FALSE from DLL_PROCESS_ATTACH. Beer currently
  warns and continues; the cause of that dependency rejection is not established.
- The terminal null call returns to main RVA `0x546c518`. The preceding export
  lookup targets the documented `RtlCreateHeap` API (identified from the lookup
  algorithm and its API-name hash); Beer has no implementation/export for it.
  The same startup sequence also looks up `RtlFreeHeap`, likewise absent. A
  coherent native heap contract is needed, not a guest instruction patch.
- Static TLS indices collide: `libhttpclient.dll` and `playfabcore.dll` both get
  slot 14; `steam_api64.dll` and `onlinefix64.dll` both get slot 19. In
  `guest_dll_finish`, the index is taken from the global DLL count *after*
  recursive import loading, rather than from a stable module allocation. This
  is a separate generic loader defect; its contribution to this failure is unproven.

The null-call path uses Beer's existing emergency redirect, so a normal host
process return is not evidence of a successful game launch. No GPU capability
conclusion can be drawn from this run. Log: `/tmp/beer-fh6-current.log`.

## What triggers RE Engine's "Unsupported graphics card" (PRAGMATA, found 2026-11-01)

The check is two D3D12 feature answers in `os/renderDeviceDX12.cpp` (device init, PRAGMATA.exe
0x140dc5000..0x140dc6700). GPU vendor, device ID, VRAM, driver version and NVAPI play no part: the
spoofed RTX 2070 SUPER identity (10de:1e84) and the real Intel 8086:4680 both fail and pass the same way.

1. **Shader model, 0x140dc62ab..0x140dc6544.** `CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, {0x69})`.
   If that fails, it retries with `{0x62}`. It aborts (code 0x5001, plain message) unless
   HighestShaderModel >= **6.2**. A result >= 6.6 only enables an optional path.
2. **64-bit atomics, 0x140dc542a / 0x140dc65e9.** `CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS11 = 40)`.
   If **AtomicInt64OnDescriptorHeapResourceSupported** is FALSE (and an engine config byte at
   `[r12+0xb9]` is set, as it is for PRAGMATA), it aborts with code 0x5023, using the format
   "%ls is not supported AtomicInt64OnDescriptorHeapResourceSupported." in the trailing `%ls` line.

BD12 currently answers SHADER_MODEL with 0 and zeroes OPTIONS11, so gate 1 fires. When a temporary
experiment returned SM 6.6 alone, gate 2 fired. With both returned, the message is gone and PRAGMATA
runs on until SIGSEGV at 0x154bfbc59, which is expected because the features are claimed but not implemented.
The experiment was removed again. A real fix means BD12 reporting a shader model and 64-bit atomics
that the DXBC/DXIL translator and the Vulkan device actually provide (shaderInt64, shaderBufferInt64Atomics,
VK_EXT_shader_image_atomic_int64). On a stack such as Proton/vkd3d-proton, the same message on a capable
GPU points to the driver not exposing int64 image atomics, or to a translator that is too old.

Debug aid: `BEER_GUEST_STACK_SLOTS=N` (alias of `BEER_GUEST_STACK_WORDS`, default 96) deepens the guest stack scan of message/TaskDialog
logs. The engine's abort helper has frames of 0x8d8 and 0x2050 bytes, so its caller appears near slot 1348.

## Status 2026-11-01: PRAGMATA and RE4 both stop only at RE Engine's GPU check (Intel UHD 770)

- **PRAGMATA:** unchanged. It shows the TaskDialog "RE ENGINE - Aborted: Unsupported graphics card" after
  BD12 device creation and the feature queries.
- **RE4:** now gets past the Steam ticket check, creates its 1920x1080 window and the BD12 device, then
  calls FatalAppExitW("Your GPU was not supported. Please check your GPU Driver.") during the feature
  queries. The earlier mid-startup NULL read (exe RVA 0x3af9295, recovered by the old ret-emu skip, which
  launched CrashReport.exe) came from incomplete WinRT stubs and is fixed:
  - HSTRING family, first-party: WindowsCreateString, WindowsCreateStringReference (caller 24-byte
    HSTRING_HEADER), WindowsDeleteString, WindowsDuplicateString, WindowsGetStringRawBuffer and
    WindowsGetStringLen. The old stub returned S_OK without producing a string.
  - RoGetActivationFactory: provides `Windows.Gaming.UI.GameBar` (IGameBarStatics
    1DB9A292-CC78-4173-BE45-B61E67283EA7). Get_Visible and get_IsInputRedirected report FALSE; the
    change events register tokens and never fire, as for a never-opened Game Bar. Any other class
    answers REGDB_E_CLASSNOTREG with a NULL factory and is logged as `[WINRT]`.
- **Real dialogs:** new `platform/beer_message_dialog.{h,c}` (libX11 via dlopen, own display
  connection, no X headers, so the ARM64 build is unaffected). MessageBoxA/W (MB_* button sets and
  defaults), TaskDialogIndirect (custom and common buttons, default button, cancellation),
  FatalAppExitA/W and NtRaiseHardError(STATUS_SERVICE_NOTIFICATION) now show a modal window with the
  title, wrapped text and buttons, and return the button actually chosen (mouse, Tab/arrows+Enter,
  Escape/close). **`BEER_DIALOGS=0`** keeps the old automatic answer for unattended runs. With no
  display the automatic answer is used as well. Verified: the window is created centred at the
  computed size; GNOME refuses screen capture from the shell, so the pixels were not machine-checked.
- RE8 75 s gate passed (BD12 ready, 2560x1440 swapchains, no fatal). Focused tests pass up to the
  pre-existing unwind assertion.
- **Launch parameters:** none are required. PRAGMATA reaches the same point in both Steam modes (default
  compat facade, or `BEER_STEAM_API_MODE=guest`). In compat mode the protector reported *"ReadConsoleW could not
  be located in KERNEL32.dll"* (a hard-error dialog). In guest mode the name was only present by accident,
  through another DLL's imports. ReadConsoleA/W are now implemented (no console attached:
  FALSE/ERROR_INVALID_HANDLE) and published through `beer_kernel32_console_exports`.

## PRAGMATA — past all protection stages; stops at RE Engine "Unsupported graphics card" (2026-10-31, current)

Current end state, on the Intel UHD 770 (the NVIDIA driver is not loaded): both
Mentha modules pass. The game creates its 1920x1080 window, passes NVIDIA's
signature check and loads Streamline with all 7 plugins. Beer's BD12 D3D12
device is created, and the engine works through its CheckFeatureSupport
queries. It then shows its own TaskDialog **"RE ENGINE - Aborted: Unsupported
graphics card. Please read the system requirements for details."** and exits
with -1. Likely cause: BD12 reports SHADER_MODEL (feature 7) and most OPTIONS*
as zero/unsupported, and the GPU is an iGPU. Next: make BD12 report the shader
model and features it really translates, and test on the NVIDIA GPU.
The manager's GPU spoof (RTX 3080 preset, `10de`/`2206`, 10240 MB) was
applied and seen by the game (DXGI GetDesc1), but did not pass the check, so
it is feature-based. **Parked until the NVIDIA GPU is back from service.** A
test-only D3D12 feature override was considered and not added.

Found with Wine as a behavioural oracle (the default prefix's Wine
ntdll/win32u symlinks are intentional, for comparison only). Fixes, in order:
- **Error 1 = the Windows-native path's raw syscalls.** On Wine the module finds
  `ntdll!wine_get_version` and takes a Wine path. Beer must not export that
  (impersonation). The native path runs `SYSCALL` with hard-coded Windows 10
  19045 numbers (0x3F NtReadVirtualMemory, 0x50 NtProtectVirtualMemory), which
  Linux ran as uname/chdir. `platform/win32_syscall.c` now uses **Syscall User
  Dispatch**: a per-thread selector (host ELF TLS) is BLOCK in guest code and
  ALLOW in host code. The import trampoline flips it on entry/exit, and every
  guest thread enables dispatch in `alloc_teb_for_thread`. A trapped host
  syscall (host code entered without the trampoline: COM methods, signal
  handlers) re-allows and re-executes. ntdll stubs use the build-19045 numbers
  for known services (table in the file; the Windows ABI of the advertised
  build, not Wine's numbering) and Beer numbers from 0x800 otherwise. The
  seccomp filter is gone. Added NtReadVirtualMemory/NtWriteVirtualMemory
  (process_vm_readv/writev, STATUS_PARTIAL_COPY) and
  ProcessDefaultHardErrorMode query/set.
- **"Entry point RtlDeleteFunctionTable / FlsAlloc could not be located in
  KERNEL32.dll":** Beer's kernel32 exported only the exe's own imports, and
  GetProcAddress returned out-of-module thunks. Two first-party manifests in
  `win32_kernel32_contract.h` fix this: `runtime_function_exports` (x64
  `ntdll.Rtl*` forwarders) and `crt_runtime_exports` (49 APIs the MSVC runtime
  resolves dynamically, published from kernel32 and kernelbase). Both are
  limited to implemented names.
- **Fault at exe RVA 0x101062f1:** protected code walks down from an imported
  function in 64 KiB steps to its module's MZ header. Exe imports from Beer
  system modules are now bound to the in-image export stubs (300 rebound), not
  to the separate MAP_32BIT thunk block.
- **SetUnhandledExceptionFilter** now records the filter, and the signal path
  calls it after VEH and SEH (EXCEPTION_CONTINUE_EXECUTION resumes).
- `DuplicateHandle(GetCurrentThread())` and `OpenThread(own tid)` return a real
  table handle; `GetExitCodeThread(-2)` reports STILL_ACTIVE.
  PathRemoveFileSpecA/W, ShellExecuteExW (logs and fails with
  SE_ERR_NOASSOC), LoadStringW, TaskDialogIndirect (comctl32 #345; the config
  is 1-byte packed; logged like MessageBox) and InitCommonControlsEx are
  implemented. Winsock gains accept, recv and recvfrom: the GSE Steam emulator
  spun on the stubbed recvfrom/accept and produced 5 GB logs.
- **Application-local static imports** (CrashHandler.dll, XeSS, FidelityFX
  loader) now load as guest modules when Beer implements none of their
  imported names, like the Windows loader. `BEER_APP_LOCAL_IMPORTS=0`
  disables this.
- **Streamline (`slInit` NULL call):** the exe verifies `sl.interposer.dll`'s
  Authenticode signature and needs `WINTRUST_SIGNATURE_SETTINGS.cSecondarySigs
  == 1`, followed by a crypt32 certificate check. New first-party
  `platform/win32_crypt32.inc` (host OpenSSL) adds CryptQueryObject,
  CryptMsgGetParam (signer info, self-relative), CryptMsgOpenToDecode/Update,
  CertOpenStore (PKCS7/MSG), CertFindCertificateInStore (subject cert),
  CryptDecodeObjectEx (CNG_RSA_PUBLIC_KEY_BLOB) and the close/free calls.
  WinVerifyTrust reports the file's real nested-signature count.
- Absolute Windows paths in guest LoadLibrary ("Z:\...\/sl.common.dll") are now
  translated through the drive mapping. Before, the Streamline plugins got
  inert handles.
- **Compatibility module handles** (crypt32, dxgi, d3d12, ...) were bare
  numbers `0x140000000 + n MiB`, which fell inside PRAGMATA's own image.
  Streamline parsed exe bytes as their headers. They are now minimal valid PE
  images at 0xF0000000+ with export tables: guest import labels plus a
  documented d3d12/dxgi list, limited to Beer implementations. This lets
  Streamline find the real CreateDXGIFactory2/D3D12CreateDevice.
- **BD12 OPTIONS1** now reports the Vulkan subgroup size range as
  WaveLaneCountMin/Max (TotalLaneCount = one wave's maximum width; WaveOps
  stays FALSE). The engine divided by the zero lane count (0xC0000094).

Diagnostics added: `BEER_UEF_PEEK=hexaddr`, `BEER_TASKDIALOG_RAW=1`.
`ShellExecuteExW` logs its guest stack. RE8 passed the 75 s gate after these
changes (`/tmp/beer-re8-after-native-services.log`). Focused tests pass up to
the pre-existing unwind assertion (syscall and Kernel32 contract tests
updated).

## PRAGMATA — native system services; Initialization error 3 fixed, error 1 open (2026-10-31, current)

Both `Fatal Error: Initialization error 3` dialogs come from two run-time mapped,
VM-protected modules (sections `.Mentha0/1/2`; the second one names itself
`Citrus.dll`). The exe copies them out of its own `.00cfg` region (VA
`0x14beb6000`). Before failing they make no API calls. A page-protection
access tracer (below) showed that each one walks `PEB->Ldr`, finds ntdll, and
binary-searches its export names for 15 natives: `ZwQueryVirtualMemory,
ZwOpenFile, ZwCreateSection, ZwOpenSection, ZwMapViewOfSection,
ZwUnmapViewOfSection, ZwClose, ZwProtectVirtualMemory, ZwQueryInformationProcess,
ZwQueryInformationThread, ZwSetInformationThread, ZwSetInformationProcess,
ZwQuerySystemInformation, ZwDelayExecution, ZwRaiseHardError`. Beer's synthetic
ntdll did not export 8 of them, so the lookup failed: **error 3 = required ntdll
natives missing**.

A related defect: Beer's ntdll exports were `mov rax,imm64; jmp rax`. The exe's
TLS stage reads service numbers out of ntdll stubs and executes `SYSCALL`
itself. It got none, so it ran raw syscalls with RAX=-1 (seen with
`strace -f -i`). Changes:

- New `platform/win32_syscall.{h,c}`: ntdll Nt/Zw exports are now the native x64
  stub shape (`mov r10,rcx; mov eax,N; test [7FFE0308h],1; jne; syscall; ret;
  int 2Eh; ret`). The service numbers are Beer-owned, in 0x800-0xFFF, and Nt/Zw
  share a number. A seccomp filter (NO_NEW_PRIVS + TSYNC) traps only that range
  to SIGSYS. The handler calls Beer's implementation with R10, RDX, R8, R9 and
  `[RSP+0x28..]`. Unknown numbers in the range get STATUS_INVALID_SYSTEM_SERVICE;
  registered names without an implementation get STATUS_NOT_IMPLEMENTED (logged
  once). `BEER_WIN32_SYSCALLS=0` restores the old jump stubs and installs no
  filter. With `BEER_API_TRACE` every service call is logged as `[SYSCALL]`,
  including file and section object names. Test:
  `platform/win32_syscall_test.c` (in `make test-input`) runs real stubs through
  the trap, including 5th and 6th stack arguments.
- `hooked_ntdll()` (VFS LoadLibrary path) used to treat any ntdll stub not
  starting with `0x48` as hooked. With native stubs this sent `voices38.v38`
  through the section path to a non-preferred base and caused an execute fault
  at `0x3b4016d0`. It now compares against the exact generated stub bytes.
- New `platform/win32_native_info.inc`: NtQueryInformationProcess (Basic,
  DebugPort, Wow64, BreakOnTermination, DebugObjectHandle -> PORT_NOT_SET,
  DebugFlags, Cookie), NtSetInformationProcess (DefaultHardErrorMode;
  BreakOnTermination -> PRIVILEGE_NOT_HELD), NtQueryInformationThread (Basic,
  Win32StartAddress, HideFromDebugger readback, BreakOnTermination,
  IsTerminated). NtSetInformationThread(ThreadHideFromDebugger) now checks
  length and handle and records the flag. Also NtQueryVirtualMemory
  (MemoryBasicInformation), NtDelayExecution, NtRaiseHardError (logged as
  `[HARDERROR]`, answered like a dismissed box), NtOpenSection (`\KnownDlls\`
  for Beer's own system modules, otherwise OBJECT_NAME_NOT_FOUND; this replaces
  the ACCESS_DENIED stub), and the Zw alias of NtQuerySystemInformation.
  Unsupported classes are logged once as `[NTINFO]` and answered with
  STATUS_INVALID_INFO_CLASS.
- `GetFileAttributesExW`/`NtQuery(Full)AttributesFile` on a Beer system-module
  name now describe the synthetic image that `CreateFile` opens (size
  0x40000). Before, they described a same-named host file.
  Note: `~/.beer/prefixes/default/drive_c/Windows/System32/ntdll.dll` and
  `win32u.dll` are deliberate symlinks to Wine's DLLs, kept for debugging and
  comparison with Wine (oracle use only, never a runtime dependency). Leave them
  in place. Since this change, Beer's attribute queries for those names no
  longer read the symlinks.

Result: error 3 no longer occurs. TLS-stage raw syscalls now resolve
(`NtQueryFullAttributesFile("\??\C:\Windows\System32\ntdll.dll")`,
`NtQuerySystemInformation(0)`). The first Mentha module resolves all 15
natives and then reports **`Initialization error 1`** via
`NtRaiseHardError(STATUS_SERVICE_NOTIFICATION, ...)`. Error 1 is decided
without any OS call (no API or syscall between export resolution and the hard
error). The module allocates and frees 0x234, 0x238, 0x651fc and 0xd36fd bytes,
then fails. It reads ~49 RDTSC samples at one site (about 450k cycles apart)
and executes no CPUID beforehand. Environment reads: PEB+0x18/+0x30/+0x120
(OSBuildNumber), the Ldr list, ntdll/user32 headers and export tables,
KUSER+0x308. No PEB debugger fields. Ruled out: CFG load-config pointers
(GuardFlags=0), VirtualAlloc granularity (64 KiB aligned), host file attributes
of ntdll. Next: identify the error-1 input. Candidates are the RDTSC timing
loop, the exe-side state handed to the module, and the payload check implied by
the two large buffers.

New opt-in diagnostics:
- `BEER_TOUCH_TRACE=<n>`: from the n-th GetSystemInfo call, logs accesses to
  TEB/PEB/Ldr/params/KUSER/system-module images/exe header. Add
  `BEER_TOUCH_ALL=1` for no dedup and `BEER_TOUCH_DUMP=<dir>` to save the module
  images at disarm.
- `BEER_CPUID_TRACE=<n>`: CPUID/RDTSC faulting with exact host results, plus
  leaf and delta logging.
- `BEER_MSGBOX_DUMP=<dir>`: dumps the anonymous mappings around a MessageBox
  caller.

RE8 passed the 75-second gate on the UHD 770 (BD12 device ready, 2560x1440
swapchains, no fatal). Every focused test passes up to the pre-existing unwind
assertion. Logs: `/tmp/beer-prag-citrus-trace-3.log` (baseline),
`/tmp/beer-prag-touchall-3.log` (export search), `/tmp/beer-prag-natives2-1.log`,
`/tmp/beer-prag-tsc-1.log`, `/tmp/beer-re8-after-win32-syscalls.log`.

## PRAGMATA — memory-capped application bootstrap

All new build and runtime checks are now run in a cgroup-v2 scope with
`MemoryMax=6G`, `MemoryHigh=5500M`, and `MemorySwapMax=1G`. This contains a guest
or loader OOM without exhausting the 14 GiB host. The current 120-second runs did
not hit the cap.

A new comparison with the existing Wine behavioral trace corrected the Steam-loop
diagnosis. The component loaded at Wine base `0x6ffff9d60000` is the shipped
`dstorage.dll` bootstrap: its DllMain reads the application-local Steam registry
root, loads `dstorage.v38`, then explicitly loads `steam_api64.v38` and
`voices38.v38`. Beer had bound the executable's `DSTORAGE.dll` imports to generic
host stubs, so that DllMain never ran; the separate stock `steam_api64.dll` wrapper
then selected a host-installed `steamclient64.dll` and waited forever in
`Steam_BGetCallback`/`Sleep(100)`.

Beer now loads the application-imported `dstorage.dll` as a normal guest PE and
prefers its real exports, while the versioned `dstorage.v38` dependency remains
application-local. This is package/native loader behavior rather than a title
check. The correction immediately reproduces the native module chain:
`dstorage.dll -> steam_api64.v38 -> voices38.v38`, and no host
`steamclient64.dll` is loaded on that path.

The bootstrap also exposed three truthful Kernel32 omissions used before loading
its adjacent versioned DLLs: `lstrcatA`, `lstrcpyA`, and `lstrlenA`. They now have
first-party implementations, stable Kernel32 ownership, and contract coverage.
The next stop is later inside the packed `voices38.v38` path at
`RIP=0x3b65a12a`, writing to main-image RVA `0x978c408` (inside `.debug`). This
means the previous Steam callback wait is gone. The next investigation is the
state producer for that write and the remaining versioned-runtime imports; no GPU
spoof or guest patch has been added. Logs:
`/tmp/beer-pragmata-memory-cap.log`,
`/tmp/beer-pragmata-dstorage-bootstrap.log`, and
`/tmp/beer-pragmata-dstorage-strings.log`.

RDR2 Path: /mnt/wwn-0x5000c500c67d4454-part1/Games/RDR2/Launcher.exe
Sekiro Path: /mnt/wwn-0x5000c500c67d4454-part1/Games/Sekiro - Shadows Die Twice/Sekiro.exe

## PRAGMATA — guest Steam interface ABI progress (current)

After the app-ID and WinTrust/module-identity fixes, the repeatable crash at
`steam_api64.dll+0x72a6` was traced to Beer's `ISteamUtils010` vtable, not guest
code or the GPU. Beer incorrectly placed `GetAPICallResult` in slot 14. Native
Steam uses slot 13 for `GetAPICallResult` and slot 14 for `RunFrame`; the wrapper's
no-argument `RunFrame` call was therefore interpreted as a six-argument result
query and wrote through a garbage output pointer. The slot contract now lives in
first-party `platform/steam_interface_contract.h` with focused coverage.

That correction removes both the host fault in `steam_utils_get_api_call_result`
and the subsequent NULL call at `steam_api64.dll+0x72a6`. PRAGMATA now completes
Steam app-ID/user/apps setup and requests `SteamController008` and
`SteamInput006`. Beer now returns one coherent offline input object for those
interfaces: initialization/shutdown succeed, controller enumeration and all other
operations truthfully return empty/invalid results. A successful 55-second CPU
run reached this post-Steam stage without the prior crash or an error dialog;
the process remained active until the external timeout. No Vulkan/BD12 device was
created, so GPU validation remains pending while the main GPU is unavailable.

The new regression test verifies the ISteamUtils slot order and interface-name
classification. Loader build, source diagnostics, the focused test and
`git diff --check` pass. Logs: `/tmp/beer-prag-steam-utils-slot.log` (first proof
of slot fix), `/tmp/beer-prag-steam-input-1.log` (post-Steam interface progress),
and `/tmp/beer-prag-steam-loop-prof-2.log` (short post-interface CPU sample).

## PRAGMATA — Steam bootstrap and readable early dialogs (current)

The post-TLS module-enumeration loop was traced to Beer's merged Kernel32/KernelBase
identity. Publishing a distinct Beer-owned `kernelbase.dll` in `PEB->Ldr` breaks
that loop and lets successful TLS runs enter ordinary Win32 startup. Guest Steam
mode (`BEER_STEAM_API_MODE=guest`) now follows the application-local wrapper path.
A distinct mapped `wintrust.dll` with a real export identity removed the prior fake
HMODULE collision.

Steam application metadata is now discovered generically from an explicit host
environment override, root `steam_appid.txt`, or `steam_settings/steam_appid.txt`,
and published before PEB/process-environment construction. The same resolver is
used by Beer's Steam ownership state. A current successful run proves the guest
sees app ID `3357650`, reaches `SteamAPI_Init`, creates Steam interfaces, and passes
the former `no appID found` failure. Its next failure is inside the guest Steam
wrapper at `steam_api64.dll+0x72a6`; this is CPU/module work, before graphics.

The small black error window was a separate generic USER32 defect, not a GPU
error. Beer modeled every `CreateWindowEx` call as the one native top-level window,
so creating `Static` and `Button` child controls resized/reused that surface and
never painted their text. Built-in `Static`/`Button` WS_CHILD controls are now
painted into the parent software-GDI surface and flushed immediately. The change
is class/WS_CHILD based and contains no title-specific text or executable checks.
Focused environment and Kernel32 contract tests pass; the loader builds and source
diagnostics/`git diff --check` are clean. Runtime dialog visual confirmation is
pending a run that reaches the dialog again; many runs now pass it and fail later.
Logs: `/tmp/beer-prag-steam-appid.log`, `/tmp/beer-prag-dialog-visible.log`, and
`/tmp/beer-prag-dialog-visible-2.log`.

RE8 Path: /mnt/56A4064AA4062CD5/Games/Resident Evil - Village8/re8.exe
Last consolidated: 2026-10-18

## PRAGMATA — latest CPU-only validation (2026-10-30)

Rebuilt and validated the newest CRT/process-state changes. Focused tests pass for
Win64 process parameters, CRT initializer callback ABI/order, onexit callback ABI,
UI-language contracts, initial TLS/entry ABI, environment handling, API-set schema,
Kernel32 ownership, and virtual-memory/string probes. Source diagnostics and
`git diff --check` are clean.

A clean 210-second PRAGMATA run completed executable TLS callbacks 0 through 3
naturally. It then remained alive until the external timeout without reaching the
former immediate second-export-lookup fault at RVA `0xf022e48`, without a fatal
loader report, and without entering Vulkan/BD12. This is measurable CPU-side
advancement relative to the earlier deterministic post-TLS fault, but not yet a
launch fix: no post-entry API activity was observed during the window.

A separate profiled run retained the known nondeterminism and stayed inside TLS
callback 2 until its 180-second diagnostic watchdog (sampled RIP RVA `0x13324ecb`).
Thus the current outcomes are: callback-2 slow/fault paths still exist, while a
successful-TLS path can now survive post-entry for several minutes without the old
lookup failure. Logs: `/tmp/beer-prag-latest-check.log` and
`/tmp/beer-prag-profile.log`. GPU-dependent RE8 validation remains deferred.

## PRAGMATA — CRT initialization ABI and native process state (2026-10-30)

Fixed the actual dependency-initialization register corruption. The dispatcher
used the latest thread-local import index when reporting an outer API's register
changes, so a nested initializer call made `_initterm`'s corruption appear under
`_register_onexit_function`. The outer frame now saves its own diagnostic index.
With that correction the warning identified `_initterm`: its initializer table
used SysV function pointers, calling real Win64 PE constructors without their
32-byte home space. Those constructors could overwrite the host frame and its
saved RSI/RDI. First-party `platform/win32_crt_init.c` retains Win64 callback types
and is compiled with full ABI/SIMD support, as is the related exit-callback module.
`_initterm_e` preserves callback order and the first nonzero initializer error.
An independent callback that writes all home slots reproduces the original ABI
failure in a negative-control executable and passes with the corrected code at
both `-O0` and `-O2`. The startup ABI warning is gone in both Pragmata and RE8.

The same callback-type defect existed in `_execute_onexit_table`. Its first-party
replacement preserves the Win64 callback type and adds checked table growth and
serialized registration. Tests cover LIFO, callbacks registering more callbacks
and reallocating the table during execution, and four concurrent registration
threads (4,000 callbacks), as well as an assembly shadow-space consumer.

Reference-trace correction: raw Wine relay totals include helper processes and
Wine's own internal callers, so they are not direct evidence that Pragmata needs
every counted API. Filtering the observed main-thread calls and caller addresses
identified `GetUserPreferredUILanguages`, which is also a static game import.
Added the documented size-query/MULTI_SZ contract for Beer's existing en-US UI
locale, language-name/ID formats, validation and short-buffer errors. Corrected
`GetUserDefaultLocaleName` to return 6 UTF-16 units including NUL, not 5, and to
fail on invalid/short buffers. The import summary is now 721 implemented / 545
zero-stub thunks; Kernel32 remains 315 names because this API was already imported.
Only reference call observations and Microsoft API documentation were used.

The direct PEB process-parameter audit found `Length` incorrectly at offset 0
(the MaximumLength slot) with the real Length at +4 and Flags at +8 left zero.
Added an offset-asserted first-party prefix and initializer: both lengths are set,
absolute pointers are marked normalized, and initial standard handles/current
directory agree with Beer's APIs. Structural tests read the literal ABI offsets.
This does not implement later process-parameter mutations or a full native RTL.

Runtime remains **blocked before graphics**, not fixed. After the initializer
correction, one three-minute sample completed all four TLS callbacks and stayed
CPU-bound until timeout; another selected the pre-existing callback-2 FNEM fault.
After the process-parameter correction, two 90-second samples respectively stalled
in callback 2 and selected that same fault. No guest code was patched, bypassed,
instruction-stepped, or forced to continue. Four separate 75-second RE8 gates
(UI languages, exit callbacks, constructors, process parameters) passed on the
Intel UHD 770, reaching BD12/BD11 and 2560x1440 swapchains without device loss.

Loader build, CLI smoke and all new focused tests pass. Undefined-behavior checks
for UI languages, process parameters and onexit pass. The complete input suite
still stops at the previously documented unwind-test handler assertion; the
unwinder was not changed. No third-party code or compatibility dependency added.

Logs: `/tmp/beer-prag-dispatch-provenance.log` (corrected attribution),
`/tmp/beer-prag-crt-init-diagnostic.log`, `/tmp/beer-prag-crt-init-{1,2}.log`,
`/tmp/beer-prag-process-parameters-{1,2}.log`,
`/tmp/beer-re8-after-{ui-language,onexit-abi,crt-init-abi,process-parameters}.log`,
and `/tmp/beer-prag-continuation-input.log`.

## PRAGMATA — string probes and tested initial-thread ABI (2026-10-30)

External Wine call observations included `IsBadStringPtrW` (80 entries), which
Beer did not implement. Added first-party `IsBadStringPtrA/W` from the documented
Win32 contract, with maximum-character bounds, ANSI/UTF-16 NUL detection, zero
length success, and safe failure on inaccessible/unmapped memory. Probes use
bounded `process_vm_readv` reads rather than changing signal handlers or directly
dereferencing guest pointers. Complete characters are checked before rejecting a
partial read, so a NUL immediately before an inaccessible page succeeds. Published
both implemented names through Beer's own Kernel32 manifest (315 exports in the
PRAGMATA run). Guard-page, read-only, unaligned UTF-16, cross-page, overflow, and
unmapped-pointer tests pass, including an undefined-behavior-sanitized build.

The initial-thread handoff also violated Win64 stack alignment: `g_entry_rsp`
is 8 modulo 16, and subtracting 32 before CALL left the TLS runner entering at
0 modulo 16 instead of 8. Replaced that inline-C stack switch with a standalone
assembly boundary in `platform/win32_entry.c`. It reserves 40 bytes before CALL
(32-byte home space plus a saved PE entry address), restores the exact entry
RSP, and tail-enters the executable. Unlike the earlier reverted inline-asm
alignment experiment, the new boundary has an independent regression test that
uses all four home slots, an aligned SIMD store, volatile-register clobbers, and
checks TLS ordering, the PE return slot, and exact final RSP across 16 stack
positions. The test passes under both optimized and loader-style no-SIMD flags.

Runtime results are **not a Pragmata fix confirmation**. A fresh pre-change
45-second baseline completed all TLS callbacks but did not reach graphics. The
string-probe-only 90-second run stalled in callback 2. After the ABI correction,
two of three 90-second attempts completed all four TLS callbacks; the other
remained in callback 2. All ended only at the external timeout with no graphics
initialization or conclusive second-lookup outcome. A planned five-minute
diagnostic run was interrupted before its 120-second snapshot and is not a
completed soak; it had completed all TLS callbacks when interrupted. Its ABI
diagnostic initially labeled the RSI/RDI clobber `_register_onexit_function`;
the follow-up above corrected that attribution to `_initterm` and fixed it.

RE8 passed separate 75-second gates after each increment on the Intel UHD 770:
ready BD12/BD11 devices, repeated 2560x1440 swapchain activity, no fatal/device-loss
line, and termination only by external timeout. Loader build, CLI smoke,
environment, API-set, Kernel32 contract, virtual-memory and entry-ABI tests pass.
The full `make test-input` run passes those tests and then fails at the already
documented `platform/win32_unwind_test.c:61` handler assertion; the full suite
is not green, and that unrelated unwinder failure was not changed here.
No Wine/Proton code, DLL, export inventory, new compatibility dependency, guest
RVA patch, forced callback return, or guest instruction skip was added.

Logs: `/tmp/beer-prag-string-probe-baseline.log`,
`/tmp/beer-prag-string-probe-1.log`, `/tmp/beer-prag-entry-abi-{1..3}.log`,
`/tmp/beer-prag-entry-abi-long.log` (interrupted),
`/tmp/beer-re8-after-string-probe.log`, and `/tmp/beer-re8-after-entry-abi.log`.

## RE8 on the Intel iGPU: zero-valued fence signal fixed (2026-10-30)

RE8 died on the Intel UHD 770 (Mesa ANV) right after window creation with
`device lost during BD12 queue submit`, followed by a SIGSEGV inside
`libvulkan_intel.so`. It was not a GPU hang: the game calls
`ID3D12CommandQueue::Signal(fence, 0)` on a fresh fence, which D3D12 allows, and
BD12 forwarded it as a Vulkan timeline signal of value 0. That is invalid Vulkan;
NVIDIA ignores it, Mesa reports "Tried to signal a timeline with value 0" and marks
the device lost. `BD12Fence.signaled` now records the highest value signaled or
queued, and `bd12_fence_claim` drops any queue or CPU signal that would not advance
the timeline (checked under `com_submit`'s submit lock, so cross-queue order holds).
75-second RE8 run on the iGPU: no device loss, no driver messages, ~21-26 fps at
2560x1440. Not re-verified on the RTX 4070 Ti SUPER (the NVIDIA driver was not
loaded during this session).

Second iGPU crash (on loading into 3D): SIGSEGV inside `vkCmdDraw` in ANV, an
`UNREACHABLE` in its polygon-mode switch over primitive topology. BD12 pipelines
carry no hull/domain stages (`has_tessellation_or_geometry` is recorded but unused),
yet D3D 33..64 control-point topologies were forwarded as
`VK_PRIMITIVE_TOPOLOGY_PATCH_LIST`, which is invalid without tessellation. Now
`bd12_cmd_set_d3d_topology` (used by BD12 and BD11) draws 3-point patches as
triangle lists and drops other patch sizes (`[BD12 DROP] draw(patch list without
tessellation)`, each size logged once). User confirmed RE8 gets into 3D on the iGPU.
Open: RE8 issues 1-control-point patch draws even at the title screen; they are
dropped now and were presumably drawn somehow on NVIDIA. Real fix: tessellation
(HS/DS) support in BD12 PSOs.

New diagnostics: `BEER_VK_DEBUG_UTILS=1` (VK_EXT_debug_utils messenger, prints
driver messages as `[VKDEBUG]`; Mesa reports device-loss reasons only through it),
and on a device-lost BD12 submit the waits/signals are printed (`[BD12] lost submit`).

## RE8 worker-thread ABI regression fixed (current working tree)

After the PRAGMATA loader changes, RE8 reproducibly reached D3D12 initialization
and then crashed while a guest worker thread returned to `win_thread_trampoline`.
The guest fault-recovery path had skipped several guest epilogues, leaving the
SysV nonvolatile registers used by the pthread C frame corrupted. The first host
instruction after the guest call (`loader.c`, immediately after the thread entry
returns) consequently dereferenced a destroyed frame pointer and terminated with
`Mid-host bad target ... has no valid guest continuation`.

`beer_call_thread_entry` is now a dedicated assembly ABI boundary. It saves the
host's `RBP`, `RBX`, and `R12-R15`, reserves Windows x64 shadow space, calls the
guest entry with `RCX=arg`, and restores the host registers unconditionally on
return. This is generic thread-entry behavior and contains no executable-specific
addresses. A 75-second RE8 run completed the formerly fatal worker recovery
sequence, stayed alive until the test timeout, and reported no fatal error or
Vulkan device loss. Verification log: `/tmp/beer-re8-thread-abi-fix.log`.

This file intentionally contains only active engineering state. Historical run
transcripts, disproven hypotheses, and stale experiments were removed.

## PRAGMATA — Wine behavioral oracle and stable locale contract (2026-10-28)

Wine was used only as an external behavioral oracle; no Wine DLL, source, address,
or export inventory was copied into Beer. The same PRAGMATA image progresses through
D3D12, Streamline, and XeSS there. Its relay trace showed `CompareStringOrdinal` as
a heavily used documented Kernel32 call (28,212 observed relay entries), while Beer
neither implemented nor published it.

Beer now implements `CompareStringOrdinal` as a locale-independent UTF-16 ordinal
comparison, including explicit lengths, NUL-terminated `-1` lengths, invariant ASCII
case folding, documented CSTR return values, and invalid-parameter failure. It is
published through the first-party Kernel32 locale contract and covered by standalone
contract tests. This is a generic Win32 implementation, not a title-specific export.

Result: Kernel32 grows from 292 to 293 owned exports. A successful PRAGMATA sample
completed all four TLS callbacks and still reached the second exhausted-lookup fault
at RVA `0xf022e48`; the derived fault moved with the ordinal-table layout to
`0x2fcc75178`. Therefore `CompareStringOrdinal` is a real missing contract but not the
specific second lookup target. RE8 passed the mandatory 75-second gate after this
change: BD12 and BD11 both initialized, 2560x1440 swapchains presented, no guest Steam
DLL or fatal runtime error appeared, and the run ended only by timeout.

Logs: `/tmp/beer-prag-compare-ordinal-2.log`,
`/tmp/beer-re8-after-compare-ordinal.log`, and `/tmp/beer-prag-wine-relay.log`.

## PRAGMATA — Wine-observed thread/string contracts (2026-10-28)

The Wine relay was reduced to observed calls only and compared against Beer's own
implementation table; no Wine export inventory or implementation was copied. Two
small documented Kernel32 gaps were implemented as first-party contracts:

- `SetThreadDescription`: validates Beer/current-thread handles, validates the
  UTF-16 description, and applies the host thread name where Linux permits it.
  The obsolete unconditional-success generated stub was removed so it cannot
  shadow the real implementation.
- `lstrcmpA/W` and `lstrcmpiA/W`: return the documented negative/zero/positive
  ordering, with invariant ASCII case folding for the case-insensitive forms.
  These functions were among the most visible missing calls in the successful
  Wine run (`lstrcmpiW` 14,422 relay entries and `lstrcmpA` 3,084 entries).

Both families are published through Beer's first-party Kernel32 contract. The
synthetic Kernel32 surface increased from 293 to 297 names. PRAGMATA still reaches
the second exhausted-lookup fault after successful TLS runs; its derived address
moves with the export layout to `0x2fcc751d8`, so neither family is that lookup's
specific missing contract. Callback 2 retains its pre-existing intermittent
slow/sentinel paths.

RE8 passed a mandatory 75-second gate after each increment. The final build reached
ready BD12 and BD11 devices, presented 2560x1440 swapchains, did not load the guest
Steam DLL, and ended only at the external timeout. Focused Kernel32-contract,
shared-data, and NT-section tests pass; implementation names remain unique.

Logs: `/tmp/beer-prag-set-thread-description-{1..3}.log`,
`/tmp/beer-prag-string-contract-{1..3}.log`,
`/tmp/beer-re8-after-set-thread-description.log`, and
`/tmp/beer-re8-after-string-contract.log`.

> **2026-10-24: the old host-snapshot D3D12 path is gone.** BD12 (graphics/d3d12v) is the only D3D12
> implementation and no longer needs `BEER_D3D12_BD12=1`. Sections below that describe the "scalar bridge", host
> shadows, resident-buffer rollbacks (`BEER_VULKAN_RESIDENT_BUFFERS`, `BEER_D3D12_EAGER_BUFFER_PUBLICATION`, ...),
> compute epochs/batching and the compat device describe removed code and are kept only as history. A recoverable
> copy of the tree before removal is `git show refs/snapshots/pre-d3d12-compat-removal` (tracked files).

## Old D3D12 compatibility path removal (2026-10-24)

Removed: `graphics/d3d12/d3d12_compat.{c,h}` (8k lines: device/queue/list/fence/resource emulation), `d3d12_compute*`,
`d3d12_graphics*`, `d3d12_vulkan_compute*`, `d3d12_vulkan_graphics*`, `renderer/vulkan/vulkan_compute.{c,h}` (the
host-snapshot compute executor) and their tests/shaders, plus ~1,000 lines of loader glue (executors, draw audit,
d3d12 present/clear/forget hooks, submission observer, stats). Kept: `d3d12_shader_translator.c` (DXBC->SPIR-V, used
by BD12), the D3D11 path (`d3d11_impl.c`, `vulkan_graphics.c`, `vulkan_indexed_renderer.c`, `vulkan_renderer.c`,
which still serve the game's movie device) and everything under `graphics/d3d12v`. New `graphics/d3d12/d3d12_api.{c,h}`
holds what survived from the compat file: `D3D12CreateDevice` (BD12 only), `D3D12GetDebugInterface`,
`D3D12SerializeVersionedRootSignature` with its `ID3DBlob`, and the guest event signaler. `vulkan_graphics.c` lost its
dependency on the compute bridge (image mirrors are inert stubs; D3D11 never had them). `make test-d3d12` now runs only
the shader-translator test; `make test-renderer` only the target-mirror and Vulkan graphics tests. Result: loader
binary 4.19 MB -> 3.34 MB, RE8 title scene unchanged at ~120 fps with no device loss.

## Primary architecture program

Preserve Beer’s loader, Win32/input/windowing, audio/media, Steam/filesystem,
DXBC-to-SPIR-V translation, tests, diagnostics, and extension hooks. Replace the
D3D12 command/resource core with direct Vulkan command-list compilation:

```text
D3D12 command-list recording
    -> lightweight ordered command IR
ExecuteCommandLists
    -> one compiler context
    -> Vulkan barriers/copies/clears/dispatches/draws/indirect commands
    -> one/few command buffers and submissions
    -> one timeline completion value
```

DEFAULT resources should be device-backed and GPU-authoritative. UPLOAD and
READBACK heaps remain host-visible. Descriptors and constants must use
submission-lifetime upload storage. Present should consume the GPU image.
The scalar bridge remains only as a named compatibility/debug fallback and for
(unproven) watchdog-sensitive work; the watchdog premise was wrong, see Device loss root cause.

Host-wait policy is an enforcement guardrail, not the main workstream. A normal
`ExecuteCommandLists` path must not return to the host between operations.

## Fixed performance baselines

- Studio splash: 15–17 FPS (~59–67 ms/frame). Must not regress.
- Actual title: ~2.2–3.0 seconds/frame depending on phase.
- Long-term target: <=33.3 ms/frame (30 FPS), then Proton-class performance.
- Peak RSS must remain safely below the 6 GiB test scope.
- No optimization may reintroduce Vulkan device loss, workload rejection, input
  or visual regression.

## Current command/resource-core state

### Ordered command IR

Each executable command embeds a canonical ordered-stream node. Dispatch,
draw, buffer/resource/texture copy, color clear, and depth clear recording append
to one command-list stream. Legacy per-kind lists remain only as ownership
containers during migration. `ExecuteCommandLists` consumes the canonical stream
as the ordering source; it no longer reconstructs command order by selecting the
smallest sequence among six list heads.

### Vulkan timeline and D3D12 fences

- The shared Vulkan device owns a timeline semaphore.
- Compute and graphics signal monotonically increasing timeline values.
- D3D12 queue-local signals associate guest fence values with that logical
  queue’s submitted timeline point.
- `GetCompletedValue` and events follow actual Vulkan completion.
- Private-fence fallback remains for platforms without timeline support.
- Scalar paths still wait at old boundaries; removing those waits requires the
  complete command-list compiler and submission-lifetime resource ownership.

### Resident DEFAULT resources (R6, partial)

Implemented and enabled by default:

- Device-resident DEFAULT buffers, including writable buffers and exact CBV
  ranges.
- Resource-specific dirty-buffer publication; unrelated buffers remain GPU-side.
- GPU-authoritative images with safe, full-range committed-image CPU-shadow page
  reclamation.
- Explicit CPU/present consumers rematerialize one requested resource.
- Resource-bearing compute epochs can record once/submit once when eligible.

Rollbacks:

```text
BEER_VULKAN_RESIDENT_BUFFERS=0
BEER_D3D12_EAGER_BUFFER_PUBLICATION=1
BEER_D3D12_RETAIN_IMAGE_SHADOWS=1
```

Still pending:

- Remove mandatory DEFAULT-image CPU-shadow dependence from all copy/descriptor
  paths.
- Submission-lifetime descriptor/CBV upload ring.
- Unified compute/graphics resource state and mirror ownership.
- Direct GPU presentation.

### Existing batching

- Compatible commands in one `ExecuteIndirect` expansion use one Vulkan render
  pass, command buffer, submission, and wait.
- Compatible adjacent indirect records can merge into that batch.
- Resource-bearing compute epochs use one command buffer/submission when staging,
  descriptor, hazard, and watchdog constraints permit.
- (Stale: the watchdog premise was disproven) loop+barrier 3D storage-image workloads retained segmented scalar
  fallback.

## Display, adapter and config reporting (2026-10-24)

- Screen size no longer defaults to 1080p: `xwayland_get_screen_size` connects to X before any window exists
  (the DXGI factory and USER32 query it earlier) and `xwayland_get_screen_refresh` reads the XRandR rate.
- DXGI: `IDXGIOutput::GetDesc` uses the real desktop; `GetDisplayModeList` / `FindClosestMatchingMode` and
  `EnumDisplaySettingsW` share one list (`dxgi_host_modes`: common sizes up to the native size, at the native
  refresh and 60 Hz). `IDXGIAdapter::GetDesc` and the previously unimplemented `GetDesc1` come from the Vulkan
  device (`beer_vulkan_host_gpu_info`: name, vendor/device id, largest DEVICE_LOCAL heap as dedicated VRAM,
  shared memory, RT/mesh/VRS availability). The adapter used to be vendor 0x1414 with 1 GiB.
- `WritePrivateProfileStringW` used to append `[section]\nkey=value` on every write; the game's `config.ini`
  reached 593 KB / 32k lines. It now parses into unique sections/keys (last duplicate wins), updates in place,
  supports NULL value/key deletion and writes atomically, which compacts old files. A backup of the bloated file
  was kept in the session scratchpad; the `[Render/Display]` and `[Render/Adapter]` sections were removed once by
  hand so the game could regenerate them (it had not rewritten them yet).
- D3D12 `CheckFeatureSupport` (BD12 and the compat device) still answers the zero/baseline structures. RE8 asks
  for OPTIONS(0), ARCHITECTURE(1), SHADER_MODEL(7), OPTIONS1(8), ROOT_SIGNATURE(12), OPTIONS2(18), SHADER_CACHE(19),
  OPTIONS3(21), OPTIONS4(23), OPTIONS5(27: RaytracingTier), OPTIONS6(30: VRS tier). Tier values are NOT yet derived
  from Vulkan: BD12 has no DXR (no acceleration structures, state objects or DispatchRays), so the honest RT tier is
  NOT_SUPPORTED even though the RTX GPU has VK_KHR_ray_tracing_pipeline/ray_query. Advertising a tier requires
  implementing DXR first. With VRS tier 0 the game rewrites `VRSSetting=Off`.

## Planned: ray tracing (DXR) support

Status (honest): none. BD12 and the compat device answer OPTIONS5 `RaytracingTier = NOT_SUPPORTED` and VRS tier 0,
and no DXR API exists (`CreateStateObject`, `BuildRaytracingAccelerationStructure`, `DispatchRays`, raytracing
shader binding tables, DXIL libraries). The host GPU (RTX 4070 Ti SUPER) exposes VK_KHR_ray_tracing_pipeline,
VK_KHR_acceleration_structure and VK_KHR_ray_query (`beer_vulkan_host_gpu_info` reports them). RE8's menu rays
options (`RayTracing*` keys in config.ini) stay off until this exists.

Work items, in order (each needs its own test that runs without RE8, like `make test-d3d12v`):
1. Enable the Vulkan RT extensions/features and buffer-device-address use for acceleration structures in the shared
   context (only when `beer_vulkan_host_gpu_info().ray_tracing_pipeline`).
2. ID3D12Device5/ID3D12GraphicsCommandList4 interfaces: `GetRaytracingAccelerationStructurePrebuildInfo`,
   `BuildRaytracingAccelerationStructure` -> `vkCmdBuildAccelerationStructuresKHR` (BLAS/TLAS, GPU-VA addressed,
   scratch and result buffers from the BD12 VA table).
3. DXIL library support: RE8's RT shaders are DXIL (SM 6.3+), not DXBC. Needs vkd3d-shader's DXIL path or an
   equivalent translator to SPIR-V with ray tracing capabilities.
4. State objects and shader tables: `CreateStateObject`, `ID3D12StateObjectProperties::GetShaderIdentifier`,
   `DispatchRays` -> `vkCmdTraceRaysKHR`, shader record layout and local root signatures.
5. Only then report `RaytracingTier` 1.0/1.1 in OPTIONS5 (and ray query in OPTIONS12/OPTIONS9 where applicable),
   keeping the Vulkan-derived `BeerHostGpuInfo` as the single source for the answer.
VRS (OPTIONS6) and mesh shaders (OPTIONS7) follow the same rule: report a tier only when the path is implemented.

## Video (logo/movies) and cursor lock (2026-10-24)

Video: the MF source reader is NOT the problem. RE8's logo is a 1920x1080 WMV from the pak; the byte stream is
extracted, ffmpeg decodes NV12 and the game locks every frame (150 frames for the logo). The frames were never
shown because RE8 plays movies through a separate D3D11 device (the one handed to `MFCreateDXGIDeviceManager`, i.e.
Beer's mostly-stubbed `d3d11_impl.c`): no NV12/video-sized texture, upload, `WriteToSubresource` or Present ever
reaches BD12. The old composite hack (`beer_mf_composite_pending_frame`) only ran from the fake D3D11
`dxgi_Present`, which the D3D12 path never calls. Fix: `beer_present_bd12_image` now presents the cached RGBA
frame while MF frames are still being locked (cache older than 250 ms is ignored, so the game's own output returns
when playback stops; a run of at least 10 paced locks is required, because the game pre-rolls ~6 frames in a burst and then idles ~11 s before the logo really starts, which briefly flashed the first frame). Verified in logs only (432 composite presents for 150 frames, FPS returns to ~85 after
the logo); not eyeballed. Limits: letterboxing/scaling is whatever `xwayland_window_present_rgba8` does, audio
sync is unchanged, and any movie that the game composites into the 3D scene (not full-screen) would still be
wrong. A proper fix is a real D3D11 device (CreateTexture2D NV12, Map/UpdateSubresource, shaders, shared
textures into BD12) or feeding NV12 into a BD12 texture the game samples.

Cursor lock: `ClipCursor` was a no-op. It now maps to `xwayland_window_set_pointer_confine`: `XGrabPointer`
with `confine_to` the window (XWayland turns this into a confined/locked pointer and emulates lock for
`XWarpPointer` recentering when the cursor is hidden); re-applied on Map/FocusIn, released on FocusOut and
`ClipCursor(NULL)`. RE8 does not call `ClipCursor` before the title screen, so this is unverified in gameplay and
menus. `BEER_INPUT_DIAGNOSTICS=1` logs `ClipCursor`, `XGrabPointer`/`XUngrabPointer`.
`SetCapture`/`ReleaseCapture` and relative-motion (XInput2 raw) are still stubs.
Two cursors (2026-10-24): RE8 draws its own cursor and hides the host one via `WM_SETCURSOR` -> `SetCursor(NULL)`,
but Beer never sent `WM_SETCURSOR`. It is now posted before mouse messages (motion rate-limited to 40 ms, buttons
always); an unhandled one falls back to the arrow like `DefWindowProc`. The pointer is also confined whenever the
host cursor is hidden (not only under `ClipCursor`). Unverified in menus/gameplay: confirm with
`BEER_INPUT_DIAGNOSTICS=1` (`SetCursor(NULL)`, `ClipCursor`, `XGrabPointer` lines).

## Borderless size, 4x logo, relative mouse (2026-10-24)

General rules only (nothing keyed to an executable): behaviour follows Win32/DXGI semantics and the real desktop.
- Borderless stuck at 1080p: `xwayland_window_set_style(resizable=0)` pins WM min/max size hints to the creation size,
  so the compositor ignored the game's later `SetWindowPos(0,0,2560x1440)`. `move_resize` now re-pins the hints, and an
  undecorated window covering the whole desktop asks for `_NET_WM_STATE_FULLSCREEN` (undone when it stops covering it).
- The presenter swapchain is rebuilt whenever source OR output size changes. The staging/upload path only checked the
  output size, so a 1920x1080 movie frame after 2560x1440 game frames was read with the wrong row stride and showed
  as a 2x2 tiling of the logo.
- Host cursor: a fullscreen (desktop-covering) window never shows the host cursor (`BEER_HOST_CURSOR=1` restores it);
  otherwise it follows `ShowCursor`/`SetCursor`. The pointer is confined while the host cursor is hidden or under
  `ClipCursor`, and released on focus loss.
- Relative motion: XInput2 raw motion (`libXi`, root window, `XI_RawMotion`) feeds `g_input.delta_*`, DirectInput
  mouse events and WM_INPUT. XWayland fills it from the Wayland relative-pointer, so deltas continue at the screen
  edge (the camera used to stop when the absolute pointer hit the edge). Absolute position events are still used for
  `GetCursorPos`/WM_MOUSEMOVE. `BEER_NO_XI2=1` disables it. Unverified in gameplay.

## Memory explosion, exceptions and longjmp (2026-10-24)

Memory: after the title scene loaded the loader grew to 10+ GB RSS and took the terminal down (OOM). Cause (found with
an LD_PRELOAD malloc-site shim that attributes >=4 MB allocations): the NVIDIA driver allocates ~8.6 MB of host memory
per `vkCreateDescriptorSetLayout` (and more per pipeline) because Beer's translator numbers bindings
`stage*0x10000 + class*0x2000 + register` (up to ~172k) and the driver sizes tables by the highest binding index.
Hundreds of lazily created PSOs therefore pinned many GB. Fix: `bd12_densify_bindings` renumbers each pipeline's bindings
0..n-1 and rewrites the SPIR-V `OpDecorate Binding` copy; `BD12ShaderBinding` keeps `stage` (used for root-parameter
visibility) and `source_binding`. Result: RSS flat at ~2.3 GB and 117-120 fps on the same scene, and descriptor-set
allocation is cheaper. Diagnostics added: `BEER_BD12_PROF=1` also prints live heap counts/MiB by type and
`vm-live`/malloc arena sizes; `BEER_DXGI_VRAM_MB`, `BEER_DXGI_SHARED_MB`, `BEER_PHYS_MB` cap what the guest is told
(shared system memory is now capped to half of RAM like Windows). None of them was the cause.

Exceptions / longjmp: the game's second movie crashed Beer because `RtlUnwind` was a no-op stub: MSVC `longjmp` calls
it and then ran into garbage (null `jmp_buf` read, fault address 0x50). Implemented properly in loader.c:
`RtlUnwind`/`RtlUnwindEx` (second-pass dispatch: walk frames, call UHANDLERs with `EXCEPTION_UNWINDING`, mark
`TARGET_UNWIND`, restore the unwound context at `TargetIp` with `Rax=ReturnValue`), `RtlRestoreContext`, and a
`RaiseException` that builds a CONTEXT, runs vectored handlers then frame dispatch (a C++ catch handler unwinds and
resumes itself). Supporting fixes: guest API calls run on a separate host stack, so the trampolines rewrite the
captured Rip/Rsp from TEB.SavedGuestRsp; PE DLLs' `.pdata` are now registered so `RtlLookupFunctionEntry` can walk frames
inside vcruntime/msvcp/concrt; `beer_virtual_unwind` now returns only the handler class asked for and reports the
Windows establisher frame (frame register or RSP before unwinding, what `setjmp` records as `Frame`) instead of the
post-unwind RSP. Verified: the first `longjmp` the game does at startup now reaches its target frame and the run is
stable for 60 s; the second-movie path itself was not re-driven after the fix. `BEER_EXCEPTION_DIAGNOSTICS=1` prints
every frame walked. The crash handler also prints the faulting module/symbol and a backtrace.

## Input mapping (2026-10-24)

Added in loader.c: layout-independent keycode->VK table (keypad, PrtSc, Pause, Win/Menu keys), full evdev->DIK
table including extended keys (arrows, Delete, Home/End/PgUp/PgDn, Insert, RCtrl/RAlt, KP Enter, KP /), extended
flag (lParam bit 24, RI_KEY_E0) and 7-bit make codes for raw input, generic Shift/Ctrl/Alt VKs in messages and
GetAsyncKeyState, X11 buttons 8/9 -> XBUTTON1/2 (WM_XBUTTONDOWN/UP 0x020B/0x020C, VK 5/6, DirectInput buttons
3/4, RI_MOUSE_BUTTON_4/5, MK_XBUTTON flags), X11 buttons 6/7 -> WM_MOUSEHWHEEL. Right click already worked
(button 3). Not yet verified by hand in RE8; `BEER_INPUT_DIAGNOSTICS=1` logs key/button events.

## Current compatibility state

Working:

- Save write/read, including Steam async completion ABI; first-run questions skip.
- Window/client geometry, pointer alignment, input, cursor, and taskbar icon.
- Terms/UI/title path reaches the title reliably.
- Audio and trailer lifetime paths are stable.

## Confirmed fixes that must not regress

- Correct root-signature v1.1 descriptor range decoding.
- Ordered buffer/texture copies and deferred indirect replay.
- Graphics CBVs refreshed at execution time.
- Structured/raw view offsets and counts.
- Primitive restart/strip-cut handling.
- Anisotropic samplers, array/cube views, large texture uploads.
- Vertex-only depth pipelines and non-indexed/instanced input handling.
- Vulkan robustness and bounded first-loss capture.
- Compute image-cache true LRU (never unconditional slot-zero eviction).
- Sampler, framebuffer, descriptor-set, texel-view, image, and buffer caches.
- Lazy DEFAULT CPU mappings and bounded Vulkan residency.

## Unsafe/disproven approaches

Do not reintroduce without isolated proof:

- Executable-name, fixed-RVA, shader-hash, or asset-specific runtime behavior.
- Treating true MSAA as single-sample.
- Broad typed DSV/sample-state approximations that previously caused device loss.
- One-workgroup-per-fence global scheduling (unusable performance).
- Dedicated compute queue without explicit semaphore ownership/state tracking.
- Per-operation staging buffers or early snapshots before GPU producers execute.
- More eligibility micro-classes as a substitute for command-list compilation.

## Clean-slate core: BD12 (graphics/d3d12v/), vkd3d-style 1:1 mapping

Decision (2026-10-21): the host-authoritative snapshot/replay bridge is the
ceiling (~1.6 ms per op, ExecuteCommandLists = 83% of host time). Replace it
with a GPU-resident core that maps every D3D12 call to its Vulkan equivalent at
call time, as vkd3d(-proton) does. Old path stays in the build until the new
core matches it (snapshot ref: `refs/snapshots/pre-rewrite`).

Mapping: Heap=VkDeviceMemory, Resource=VkBuffer/VkImage bound in heaps (no host
shadow for DEFAULT), GPU VA=buffer device address + sorted VA table, command
list=VkCommandBuffer recorded at call time, ResourceBarrier=pipeline barrier
2 (state->stage/access), ExecuteCommandLists=one vkQueueSubmit2, Fence=timeline
semaphore, descriptors=GPU-visible heap resolved at record time, PSO=cache +
on-disk VkPipelineCache, present from the GPU image. Large 3D storage-image
dispatches are segmented by the watchdog path (see Device loss root cause: likely removable).
Fallback if M2 stalls: embed vkd3d-proton behind `BEER_D3D12_BACKEND`.

Shared Vulkan context now requests API 1.3 and enables BDA, sync2, dynamic
rendering, descriptor indexing, scalar layout (`beer_vulkan_modern()`); old
bridges are unaffected (`make test-renderer` passes).

| Milestone | Scope | Status |
| --- | --- | --- |
| M1 | device, heaps, buffers, VA table, timeline fences, queue, allocator/list, buffer barriers, VA-addressed compute dispatch | DONE: `make test-d3d12v` passes; upload->dispatch->readback in exactly 1 submit; 11.8 us per record+submit |
| M2 | descriptors (GPU-visible heap), root signatures, compute PSOs, shader translation hook | DONE (core): `make test-d3d12v` M2 passes; descriptor table + root CBV + root constants + null descriptor, 2 bound dispatches in 1 submit; 27.5 us per bound dispatch incl. GPU run. `VK_EXT_texel_buffer_alignment` is enabled when available and its per-uniform/storage alignment properties drive typed buffer views; the 4-byte-aligned R32 SRV regression passes on NVIDIA. Open: DXBC translator -> BD12ShaderBinding bridge, descriptor-set dedupe |
| M3 | images, state->layout barriers, copies, image/sampler descriptors | DONE (core): `make test-d3d12v` M3 passes; buffer->image, sampled+storage image, sampler cache, image->buffer, image->image, 1 submit. Layouts are derived from D3D12 states (no tracker, vkd3d-style); first use does UNDEFINED->creation-state layout. Open: clears (move to M4 with attachments), implicit COMMON promotion uses TRANSFER layouts, depth/stencil plane copies, MSAA resolve |
| M4 | graphics: dynamic rendering, draws, indirect, clears | DONE (core): `make test-d3d12v` M4 passes; pipeline from reflected bindings, vertex/index buffers, root constants as scratch CBV, depth test, CW-front culling, y-up via negative-height viewport, indexed/base-vertex/indirect draws, clears (idle and in-pass), 1 submit; 0.55 us per draw incl. descriptor resolve (old path ~1600 us/op). Moved to M5: GPU-image swapchain present (needs vulkan_presenter.c API), ExecuteIndirect command signatures. Open: stencil/MSAA resolve tests, blend/MRT tests, descriptor-set dedupe |
| M5 | COM shim + loader wiring behind a flag; RE8 splash then title, 240 s soaks under `MemoryMax=6G` | IN PROGRESS (2026-10-24): COM shim is the only D3D12 implementation; `BEER_BD12_FLIGHT_RECORDER=/path` keeps a bounded record of recent submissions. Startup OOM was fixed by compiling PSOs on first bind (optional `BEER_BD12_ASYNC_PSO=1`); RSS stays ~3.6 GiB under `MemoryMax=6G`. The RE8 device loss (Xid 109) is FIXED, see "Device loss root cause" below. Open: 240 s soak, matched FPS comparison, performance work. |
| M6 | delete the old path | DONE (2026-10-24), see "Old D3D12 compatibility path removal" |

### Device loss root cause (2026-10-24): FIXED

Symptom: RE8 on BD12 hit `watchdog list failed: VkResult=2`, then device lost, with a
matching NVIDIA `Xid 109 CTX SWITCH TIMEOUT` in the kernel log (about 20 s after launch, every run).

Root cause: `resolve_one` (bd12_bind.c) ignored `D3D12_SHADER_VISIBILITY` on root parameters. RE8's
root signature has separate `b1` root parameters for the vertex and pixel stages. The skinning vertex
shader (vs `bc4c5107c004f662`) got the pixel stage's `b1` = `{1.0f,...}`; it uses `b1[0].x` as an
unsigned loop bound, so it ran about 1.07 billion iterations per vertex. The GPU sat at 100% (~100 W)
for ~5 s until Xid 109. Fix: `visibility_matches()` filters root parameters by the stage encoded in the
binding number (`binding >> 16`: 0 compute, 1 vertex, 2 pixel, 5 geometry, 6 hull, 7 domain).
Verified live: 100 s, 120 s and 180 s runs with no device loss and no Xid; before, every run failed.

Other defects fixed on the way (valid, but not the cause of the Xid):
- `bd12_queue_submit` only submitted the last recorded segment of a split list; it now submits every segment.
- Segment command buffers are reused across re-recordings instead of leaking one per segment per frame.
- `ClearState` resets binding state only, not execution bookkeeping.
- `bd12_cmd_append_segment` marks all graphics state dirty: a new command buffer has nothing bound.
- Vulkan 1.2 `drawIndirectCount` is now enabled (needed by `vkCmdDraw*IndirectCount`).

Corrections to earlier notes (the old device-loss sections were removed; they were wrong):
- The 5 s in `result=2` / `VkResult=2` is Beer's own host timeline-wait timeout, not an NVIDIA limit and
  not a measure of how long a dispatch ran.
- Tiling, watchdog segmentation, per-dispatch isolation and screen-pass tiling chased a GPU time limit
  that was never the problem. They add many submits and host waits and are the prime suspects for the
  performance gap (see Performance).
- Shaders `af5e96c297ccd1ed`, `9aaf1cbbe609609a`, `0febfe1a270857df`, `03a26e9c4a34dd60` were never the
  cause. NV checkpoints "stuck before the next segment" only meant the hung work had not reached a
  marker; they report the last command reached. The shader-hash special cases
  (`RE8_SCREEN_*_SHADER_HASH`, fast-copy hash) also violate the "no shader-hash behavior" rule.
- Temporary env diagnostics still in the code, to delete with the watchdog machinery:
  `BEER_BD12_ISOLATE_DISPATCHES`, `SKIP_DISPATCH_HASH`, `SKIP_BINDS`, `CLAMP_LOOP`, `CLAMP_GROUPS`,
  `NULL_BIND`, `TRACE_SHADER`, `NO_WATCHDOG`, `NO_WAVE_WAIT`, `WAVE_LOG`, `DUMP_SHADER_INPUTS`,
  `BEER_VK_CHECKPOINTS`, `BEER_PRESENT_SKIP_ALL`.
- The Steam runtime moved: set `BEER_VKD3D_SHADER_LIBRARY` to
  `~/.local/share/umu/steamrt4/steamrt4_platform_4.0.20260714.251823/files/lib/x86_64-linux-gnu/libvkd3d-shader.so.1.18.0`
  (without it every shader fails translation).
- Method that found it: per-command `vkCmdSetCheckpointNV` markers to find the hung draw, then logging the
  CBV bound to that draw's PSO. Inspect the bound data before blaming the shader.

Known open bugs: `cl_execute_indirect` ignores the count buffer for dispatch signatures and runs
`max_count` indirect dispatches; static samplers ignore shader visibility.

Each milestone has a self-contained test that runs without RE8
(`make test-d3d12v`).

## Performance state (2026-10-24, BD12, RTX 4070 Ti SUPER, RE8 title scene)

Goal: vkd3d-proton level (engine cap ~120 fps). Measure with `BEER_BD12_FPS=1` (integer-math logger; the
loader is built without SSE so varargs doubles print as 0), `BEER_BD12_PROF=1`, `BEER_BD12_SAMPLE=1`.

| Step | Title-scene frame time |
| --- | --- |
| Watchdog segmentation (wrong premise) | ~264 ms (3.7 fps): ~1,500 tiny submits + host waits per frame |
| Watchdog machinery deleted | ~19-20 ms (~50 fps) |
| Presenter no longer waits for its blit | ~11.5 ms (~85-87 fps); user later measured ~80 fps |

What was removed: `submit_watchdog_list`, `bd12_queue_submit_watchdog*`, dispatch tiling/isolation/screen-hash
and shader-hash special cases, input-dump/capture code, `BEER_BD12_*` watchdog diagnostics. `bd12_cmd_append_segment`
no longer takes a watchdog flag. The M1/M2 tests were rewritten for the plain submit path (M1-M4 pass; the COM
test was NOT re-run after the removal and appeared to hang: check `bd12_com_test.c` first).

Presenter change (vulkan_presenter.c, direct-image path): no `WaitForFences` after the blit submit. The next
present waits for the previous blit (1 frame of CPU/GPU overlap); per-swapchain-image `render_finished_image[]`
semaphores replace the single `render_finished`; `vulkan_presenter_wait_source()` is called (weak symbol) by
`com_reap`/`com_defer` in bd12_com.c before any resource is destroyed, because the previous blit may still
read a guest image. If a use-after-free of a present source ever appears, look here.

Profilers (all opt-in, in bd12_device.c / BD12_PROF_* macros in bd12.h, printed every ~2 s from queue_execute):
- `BEER_BD12_PROF=1`: ms/calls for execute, submit, pso compile, descriptor resolve, fence wait, present.
- `BEER_BD12_SAMPLE=1`: 2 kHz SIGPROF RIP histogram (module+offset via dladdr; resolve with addr2line on
  `./loader` offsets) plus 14-frame stacks of the render thread (`g_bd12_render_tid`, set in queue_execute).
  `perf` is blocked (perf_event_paranoid=4) and `gdb -p` fails (ptrace_scope=1); this is the substitute.

Findings at ~11.5 ms/frame (before the stack sampler was usable):
- Render thread ~96% CPU, GPU only ~37% busy: CPU-bound on the render thread.
- BD12 host work is small: execute 7 ms and submit 10 ms per 2 s; descriptor resolve ~220 ms per 2 s
  (about 1,300 resolves/frame, ~1.3 ms/frame, about 11%); present ~40 ms per 2 s after the change.
- RIP histogram showed a hot spin loop in `libnvidia-glcore.so.610.57.04` (offsets 0xdd0a25-0xdd0a75) on the render
  thread and on ~7 other threads (driver threads, 17-30% CPU each). The render thread's share (~45% of its samples)
  needs a call stack to attribute (which Vulkan call spins). Next step: run with `BEER_BD12_SAMPLE=1` and read
  `[BD12 STACK]` blocks.
- Every `com_submit` waits on the previous retire serial (ALL_COMMANDS): all submissions are serialised on the
  GPU, including across D3D12 queues (no async compute overlap). Candidate to relax.
- `bd12_resolve_descriptor_set` allocates and writes a fresh set per draw/dispatch; caching by
  (root-arg/descriptor hash) is the obvious reduction.
- The default (non-BD12) path was never perf-compared; it stays as the compatibility fallback.

## Validation gate after every slice

Run:

```bash
make test-d3d12
make test-renderer
make -B loader
git diff --check
```

Then one short `MemoryMax=6G` smoke run. Stop immediately on device loss,
rejection, OOM, staging failure, input/visual regression, or slower matched
workload timing.

## Gameplay bottleneck / pop-in investigation (RE8)

Symptom: objects pop in/out and get worse after a 180° turn, which points to a CPU/streaming bottleneck rather than a draw-distance problem.

Findings and fixes:
- `bd12_buffer_view` used a linear scan per descriptor resolve and was the render thread's top hotspot. It now uses a per-buffer open-addressed hash (`view_hash` in `BD12Buffer`). Descriptor resolve cost fell from ~3.5 us to ~1.1 us.
- `heap-create` cost ~0.8 ms per call because every DEFAULT heap ran a command pool + fill + submit + fence zero-fill. Image-owned heaps now skip it (`bd12_heap_create_unzeroed`, used by `bd12_image.c`). Cost is now ~0.15–0.27 ms per call. Buffer heaps still zero-fill. Batching those into a shared command buffer is a remaining TODO.
- Real occlusion and timestamp queries are implemented (query pools, Begin/End/Resolve). Before this, they were no-ops and resolved to zeros. They have not been tested in gameplay yet.
- `IDXGIAdapter2/3` is accepted, including `QueryVideoMemoryInfo`, backed by heap byte counters. The game queried it ~6000 times per session and was refused before.
- Still unsupported: multi-argument `ExecuteIndirect` signatures (work is dropped), dispatch-signature count buffers, `SetPredication` and `DiscardResource` (no-ops). `[BD12 DROP] cumulative:` lines are printed every 5 s when anything is dropped.
- Diagnostics: `BEER_BD12_PROF=1` (per-section timings, heap counters), `BEER_BD12_SAMPLE=1` (RIP histogram), `BEER_COM_DIAGNOSTICS=1` (refused QueryInterface IIDs).

### RE8 mesh pop-in: status as of 2026-10-24 (UNRESOLVED)
Symptom: in gameplay, floor/furniture/characters vanish and reappear when the camera turns or moves slightly. GPU-driven culling (ExecuteIndirect + compute compaction) yields wrong draw args.
Fixed on the way (did not cure it): D3D12 min/max sampler reduction decoding in `sampler_from_desc`.
Ruled out (user re-tested each): barriers (`BEER_BD12_SYNC_ALL`), CPU/GPU timing (`BEER_BD12_SYNC_SUBMIT`), dropped commands (no `[BD12 DROP]`), heap zero-fill, queries, oversized texel-buffer views (`BEER_BD12_VIEW_LOG`: none >128 MiB, no VIEWFAIL), null/misaligned views, upload memory coherency (coherent), subgroup-barrier patch of workgroup-memory accesses (`BEER_SPV_SYNC=1|2`, experimental, off by default).
`BEER_BD12_INDIRECT_FORCE=1` (ignore GPU count) brings some meshes back but the floor still flickers => per-draw instanceCount/visibility is wrong, not only the count.
Pipeline per frame: 4c024a9c (object classify: frustum/camera-inside/sub-pixel -> 0/1/2), af5e96c2 + ad2f25c1 + 06481fce (arg compaction; 06481fce uses 32-wide groupshared atomics with no barriers), 427af29f (meshlet/cone bounds).
Next step: capture one gameplay frame's cull inputs/outputs (cb, bounds, flags, args) via copy-to-readback and replay the shader on CPU to see whether the GPU result or its inputs are wrong.
New diagnostics: BEER_BD12_SYNC_ALL, SYNC_SUBMIT, INDIRECT_LOG, INDIRECT_FORCE, TRACE(+_FILE), DUMP_SHADERS=<dir>, VIEW_LOG, SPV_SYNC.

### DXR (ray tracing) groundwork — 2026-10-24
- `third_party/dxil-spirv` (HansKristian-Work/dxil-spirv, MIT, cloned with submodules) builds with `make dxil-spirv`
  into `third_party/dxil-spirv/build/libdxil-spirv-c-shared.so` (C API `dxil_spirv_c.h`). Intended to be dlopen'd like
  libvkd3d-shader, only for DXIL (SM6+) shaders and DXR libraries; DXBC stays on vkd3d-shader.
- Still to do, in order: enable VK_KHR_acceleration_structure/ray_tracing_pipeline/ray_query + features in
  `vulkan_context.c`; ID3D12Device5/CommandList4 (prebuild info, BLAS/TLAS build); state objects + SBT + DispatchRays;
  only then report RaytracingTier in OPTIONS5. RE8 shaders seen so far are all DXBC (SM5), RT libs would be DXIL.
- DONE (stage 1): `vulkan_context.c` now enables VK_KHR_acceleration_structure + ray_tracing_pipeline + ray_query +
  deferred_host_operations and their features when all are supported (`beer_vulkan_ray_tracing_enabled()`, opt-out
  `BEER_NO_RT=1`). Verified the RTX 4070 Ti SUPER device still creates and the title loads. No D3D12 RT API exposed yet,
  OPTIONS5 still reports NOT_SUPPORTED.
- DONE (stage 2, acceleration structures): `graphics/d3d12v/bd12_raytracing.c` implements
  GetRaytracingAccelerationStructurePrebuildInfo (vkGetAccelerationStructureBuildSizesKHR), BuildRaytracingAccelerationStructure
  (BLAS triangles/AABBs, TLAS instances, update), CopyRaytracingAccelerationStructure (COMPACT runs as CLONE, reported
  compacted size == current size) and EmitRaytracingAccelerationStructurePostbuildInfo. AS objects are created lazily per
  (buffer, offset) and freed with the buffer. D3D12 instance descriptors have the same 64-byte layout as
  VkAccelerationStructureInstanceKHR and AS address == buffer VA (verified at runtime, logged as `[BD12 RT] ... matches VA`),
  so no translation pass is needed. COM: ID3D12Device3/4/5 and GraphicsCommandList1-4 IIDs are answered only when RT is
  available (vtables extended; unsupported slots are no-ops/E_NOTIMPL). Buffers get AS-storage/build-input/SBT usage when
  RT is on. Test: `make test-bd12-rt` builds a triangle BLAS+TLAS and traces two rays with a ray-query shader (PASS).
- STILL TO DO: DXIL shader path via dxil-spirv (inline ray query in SM6.5 shaders; DXR libraries), CreateStateObject +
  shader tables + DispatchRays (vkCmdTraceRaysKHR), CheckFeatureSupport OPTIONS5/OPTIONS12 tier reporting (keep
  NOT_SUPPORTED until DispatchRays works). Note the file bd12.h was accidentally truncated and rebuilt from a backup plus the
  logged edits on 2026-10-25; it compiles and runs at 120 fps, but diff it against intent if something looks missing.
- DXIL/DXR design findings (2026-10-25): dxil-spirv exposes the full vkd3d-proton API (`dxil_spirv_c.h`: remapper callbacks for
  SRV/UAV/CBV/sampler bindings, RDAT subobjects, physical-storage-buffer and bindless options). BD12's current binding model
  builds ONE static VkDescriptorSet per draw/dispatch from the bound root signature (texel buffers for raw/structured buffers),
  which cannot express DXR: local root signatures are per shader record, and hit shaders index descriptor tables/heaps
  dynamically. DXR therefore needs a bindless model: mirror D3D12 descriptor heaps into update-after-bind VkDescriptorSets
  (descriptor indexing is already enabled on the device), pass root arguments via push constants/VA, and let dxil-spirv's
  remappers target that layout. No DXC binary is available on this host to produce test DXIL (VS Code/IntelliJ ship Windows
  dxcompiler.dll only); real DXIL has to come from the game.
- DXR probe results (2026-10-25, `BEER_DXR_PROBE=1`, optional `BEER_DXR_PROBE_SM=<hex>`; reports OPTIONS5 tier 1.1, SM override opt-in):
  with RT off in config.ini RE8 ignores DXR. With RT ON (config `RayTracing=true`) RE8 at boot calls
  `CreateStateObject` thousands of times (type 3 RAYTRACING_PIPELINE, 11 subobjects: DXIL_LIBRARY 150-176 KB with 6 exports,
  4 HIT_GROUP, shader config, pipeline config, global+local root signatures) and also creates DXIL vertex shaders and a DXIL
  compute shader (`cd27d3a4...`) that vkd3d-shader cannot scan (-3). So DXR needs dxil-spirv for ALL stages (VS/PS/CS + RT libs),
  not just RT. `config.ini` RayTracing was reset to false after probing (the game rewrites it from the menu toggle).

### CANONICAL STATUS: RE8 mouse buttons ignored for gameplay actions (updated 2026-10-25) — ROOT CAUSE FOUND AND FIXED (needs user verification in gameplay)
**Symptom.** In RE8 the mouse buttons do nothing for gameplay actions (aim with RMB, fire with LMB, RMB-cancel / photo-frame put-back) and right-click-to-close does nothing in menus; left clicks on on-screen UI buttons work; keyboard (Esc included) works; mouse look works. Esc not closing some menus is intended game behaviour, not part of this bug. With the game's "invert mouse buttons" setting the primary click moves to the right button, which is consistent with a gate in front of the action layer rather than a button mapping problem.
**Root cause (isolated by instrumentation, user-verified).** RE8 keeps the `held/pressed/repeat` action predicates behind a *cursor-inside-active-viewport* check. In this build the input-mode getter returns `0x2101` (effective mode 1); for mode 1 the predicates first call the function at `0x1445fce90` (img offset `0x45fce90`) and only accept the (otherwise correct) button mask when it reports that the game's internal pointer lies inside the active viewport. Mode 7 skips the check. With Beer that call returns false, so every action predicate is rejected although the button bits are correct. UI buttons use a different path (cursor hit-testing), which is why they still work.
**Verified correct, so NOT the cause** (do not re-investigate): X11 -> WM_*BUTTON* messages, WM_INPUT RAWMOUSE `usButtonFlags` (RE8 uses the raw-input backend, class B vt `0x1472c7ec8`; the DirectInput mouse wrapper is never selected), DirectInput state/size/caps/EnumObjects/GUID path, button order (DirectInput numbering fixed earlier via `di_index[]`), device identity (`GetRawInputDeviceList/Info`), `GetSystemMetrics` (mouse present, 5 buttons), WM_INPUT wParam (RIM_INPUT while focused), per-device state `A+0x120/+0x128/+0x12c`, merged global state (RMB=2, LMB=1 and LMB+RMB=3 observed correct in gameplay), action mask resolution (aim fallback mask 2 stays 2, no LMB/RMB swap), the final held-bit comparison (match=1), GetAsyncKeyState/GetKeyState polling, input hooks (none installed), XInput (disconnected), foreground/active/focus answers, ClipCursor/SetCursorPos/ShowCursor/SetCapture (never called by the game), QPC, Steam remote-storage keybind persistence. Defensive fixes made on the way are real and stay (stable raw-input slots, DirectInput size check and caps, SM_* values, Steam async-read lifecycle) but none changed the symptom.
**FIX APPLIED (2026-10-25, VERIFIED BY THE USER, bypass and all RE8 mouse debug code removed).** The "cursor over the client area" flag the gate tests is byte `+0xaa` of the window object (`[[mgr+0x48]+0x10]` with `mgr` at `0x14c49f418`). RE8's window procedure sets it in the `WM_NCHITTEST` handler (`0x144265b0c`..`b19`: `DefWindowProcW(hwnd,msg,wp,lp) == 1` i.e. HTCLIENT) and clears it for the other branch; a second writer family (`0x144981b7a`/`cb5`) sets it to 1 when display mode (+0xfc) is 5, else to `(+0xd8 == 0)`. Beer never sent `WM_NCHITTEST` (Windows sends it, with the screen position in lParam, before WM_SETCURSOR and mouse messages) and its `DefWindowProcW` returned 0 for it, so the flag stayed 0 forever (measured: 43,019 gate calls, `aa=0` every time, the position test was never reached). Changes in `loader.c`: `post_wm_setcursor` now also queues `WM_NCHITTEST` (lParam = screen x/y) before `WM_SETCURSOR`; `impl_DefWindowProcW` answers `WM_NCHITTEST` (HTCLIENT inside the client area, HTCAPTION/HTBORDER for a decorated frame, HTNOWHERE outside the window). Measured after the change: `aa=1` on 25,855 of 25,855 calls and pointer positions inside the 2560x1440 viewport, so the gate returns true naturally. The user confirmed aim/fire/cancel work; the opt-in bypass and the RE8 mouse instrumentation were then removed. Lesson: when a game stores state from a message handler, check that Beer sends the message at all (NCHITTEST/SETCURSOR/MOUSEACTIVATE/ACTIVATE families).
**Workaround (REMOVED).** `BEER_RE8_CURSOR_GATE_BYPASS` patched `0x1445fce90` to `mov al,1; ret`; deleted after the real fix was verified.
**Proper fix (historical plan, superseded by the FIX APPLIED paragraph above).** Make Beer's cursor/viewport state satisfy RE8's check naturally. Next steps: (1) disassemble `0x1445fce90` (dump with BEER_CALLER_DUMP/BEER_MODULE_RANGE or gdb `x/60i` at `g_img+0x45fce90`) and identify exactly which inputs it compares: most likely the internal pointer position (fed by raw relative deltas and/or `GetCursorPos`/`ScreenToClient`) against a viewport rectangle (fed by `GetClientRect`, window/client size, DPI, or the swapchain/back-buffer size, possibly the pre-borderless size); (2) with `BEER_PEEK_OBJ`/gdb read both at the moment of an RMB press in gameplay and see which is out of range (e.g. pointer pinned at 0,0 or at a stale pre-resize coordinate while the viewport is 2560x1440, or a viewport still 0-sized); (3) fix the producing API (`GetCursorPos`, `GetClientRect`, `ClientToScreen`, relative-mode pointer integration, or window-size messages), re-test with the bypass OFF, then delete the bypass. Related existing facts: Beer uses a relative pointer (XI2 raw deltas) in gameplay and the window is borderless/resized, both plausible sources of the mismatch.
**Tooling note.** The RE8 mouse instrumentation (BEER_RE8_ACTION_TRACE, BEER_PEEK_OBJ/PEEK_ACTIVE, BEER_WATCH_*, BEER_CALLER_DUMP/MODULE_DUMP/MODULE_RANGE/PTR_SCAN, BEER_DI_NO_ENUM, RE8-specific hook signatures) was removed on 2026-10-25 once the cause was found; the generic tools (BEER_HOOK_LOG, BEER_PATCH_BYTES, BEER_API_TRACE, BEER_INPUT_DIAGNOSTICS, BEER_MESSAGE_DIAGNOSTICS) remain. Technique that found it: break at the failing predicate in gdb, read the byte it tests, then scan the executable image for writers of that field offset and disassemble them.
**Note on parallel work.** `platform/win32_input.h` and `platform/directinput_format.h` had uncommitted edits made outside the RE4 sessions (added RawInputDeviceList/Info types); not part of this entry.

### (history, superseded by the canonical section above) Mouse button input problems in RE8 menus (reported 2026-10-25)
Symptoms: only LEFT click on on-screen buttons works. Right click never closes menus (also reported earlier) and ordinary
left clicks elsewhere are intermittent. With the game's mouse buttons inverted in settings, RIGHT click then works for
buttons but LEFT does not register. Keyboard/gamepad-style "press" on buttons always works. The user got stuck in settings
because right-click-to-back does nothing.
Suspicions (not verified): (1) RE8 reads buttons through Raw Input (WM_INPUT RAWMOUSE usButtonFlags) and/or polled
GetAsyncKeyState/GetKeyState(VK_LBUTTON/VK_RBUTTON/VK_MBUTTON); only the WM_*BUTTON* message path is delivered correctly,
so any button the game reads via the other path is missing (the earlier side-button investigation showed raw+WM events were
delivered, but polled key state was never checked). (2) Edge-triggered polling: a fast down+up between two game polls is lost if
button state is only visible through events. (3) Button swapping: `SM_SWAPBUTTON`/`GetSystemMetrics`, `SwapMouseButton` and
the logical-vs-physical mapping after inversion look unhandled. (4) Clicks dropped while the pointer is re-captured/locked
when the cursor mode changes (menus <-> gameplay). Next step: run `BEER_INPUT_DIAGNOSTICS=1`, press each button in a menu and
compare delivered WM_INPUT flags, WM_*BUTTON* messages and GetAsyncKeyState results.

### RE8 pop-in investigation, findings after frame capture (2026-10-25) — STILL UNRESOLVED, safe to park
Tooling added (all opt-in, no effect on normal runs): `BEER_BD12_TRACE_FILE=<path>` (touch it to trace the next present, re-armable),
`BEER_BD12_CAPTURE_DIR=<dir> BEER_BD12_CAPTURE_CS=<hash-prefix,...>` (copies every bound buffer of the selected compute
shaders before/after each dispatch of the traced frame, 16 MiB clip, thread-safe; WARNING ~2 GB per frame on /tmp tmpfs),
`BEER_BD12_CAPTURE_TWICE=1` (re-run each dispatch to check determinism), `BEER_BD12_BIND_LOG=1` (every compute buffer binding
with GPU VA during the traced frame), `BEER_BD12_FORCE_INST=1|2` (draw ExecuteIndirect from an arg copy with instanceCount
forced to 1; 2 also ignores the GPU draw count), `BEER_SPV_FLOAT_CONTROLS=0` (disable SignedZeroInfNanPreserve, default on),
`BEER_SPV_SYNC=1|2` (subgroup barriers around workgroup memory; no effect). Python replays live in the session scratchpad only.
Verified by CPU replay of captured bad frames: classification shader 4c024a9c (667 objects, 0 mismatches), draw-arg shader
af5e96c2, merge/compaction shader 06481fce (90 groups: GPU count == CPU runs == non-zero records), 061bd7a2 camera-inside-box
flags (0 mismatches). ad2f25c1 is deterministic apart from its in-place list compaction. So the GPU culling/compaction chain computes
exactly what its inputs say on this GPU; the camera constants are self-consistent (3 side planes meet at cb0[7..9].w).
Experiments: FORCE_INST=1 (inst=1, GPU count kept): no change. FORCE_INST=2 (ignore GPU count too): characters such as Mia no
longer pop in/out, the black floor patch is unchanged. => character draws are dropped by the GPU count/instance data, the floor
is NOT dropped by that mechanism. The floor behaves like a view-dependent lighting/visibility input: moving the camera slightly up
turns it black, down restores it; distance also matters. Capture of 061bd7a2 shows nested room-volume boxes (e.g. 15.6x4.3x16.8 m,
a 15.7x0.47x16.6 m slab at y -500.3..-499.8) with camera y = -498.39 inside the large ones only; flag 65535 means camera inside.
Screenshots show the furniture lit and the wooden floor itself black in a polygonal patch, so the floor is possibly drawn but
unlit/with wrong data rather than culled. Not yet checked: which pass produces floor lighting (clustered light culling 0d8b3b7d,
bd066b41, GI/probe volumes), skinned-mesh bounds from 413631d7/47a89d6c (characters), lavapipe cannot be used (device lost at
first submit). Natural next step: capture 0d8b3b7d/bd066b41 (+ their light lists) in a bad vs good frame and replay.
Also done this session: DXIL (SM6) shader path (`graphics/d3d12/d3d12_dxil_translator.c`, dxil-spirv, bindless descriptor-heap mirror
`bd12_mirror.c`; enable with `BEER_DXR_PROBE=1 BEER_DXR_PROBE_SM=66`, title scene verified correct), acceleration structures,
see sections above.

### Pop-in investigation, latest narrowing (2026-10-25)
Video of the bug (frames at 2 fps) shows the black floor/wall regions have a STEPPED edge matching the 104x117 px light-grid tiles
(32x16 tiles over 3328x1871, 32 exponential depth slices, 3D uint grid + light-mask list). Light culling pass 0d8b3b7d was replayed on
the CPU for bad and good frames: 0 mismatches over 2112 sampled cells each (offset in the grid value is a BYTE offset). So the lighting
data is computed correctly for the lights the game submits.
Draw-list diff, bad frame vs good frame (BEER_BD12_CAPTURE_DRAWS=1 + trace trigger): the game's CPU does NOT issue three whole
ExecuteIndirect calls in the bad frame (PSOs bc397350 / bb12e281 / 1aa6c38d, single draws of 4944 / 600 / 576 indices, count word 65535 =
"camera inside box" flag from 061bd7a2, args at buffer de9b2808xx; PS 4eaa7c68 is a 3098-line deferred light-volume shader with a
shadow comparison sampler and Texture2DArray), and issues two extra direct draws of PSO d23c868f (VS a058c4b5, PS 79b3ee1f: a trivial
ray-direction/sky pass, no depth/cull/blend). Partially: PSOs 1130bacd and 04be3b67 draw fewer records in the bad frame.
=> the decision not to draw those light volumes is made by the game on the CPU, from data we supply (timing, queries, readbacks,
fences, DXGI/window properties, input) or from its own camera logic. GPU timestamps resolved per frame: one pair, delta ~23 us
(BEER_BD12_TS_LOG=1); not obviously wrong. Open candidates: CPU readbacks of GPU data (readback heap contents/fence timing),
frame-time based quality scaling, camera-inside tests on CPU. Diagnostics added: BEER_BD12_PSO_LOG (PSO state + VS/PS DXBC hashes),
BEER_BD12_CAPTURE_DRAWS, BEER_BD12_TS_LOG, [DRAW] lines in traced frames.

### RE4 Remake (re4.exe) bring-up — paused 2026-10-25
Game dir: /run/media/abhineet/56A4064AA4062CD5/Games/Resident Evil 4/re4.exe (RE Engine, steam_emu.ini/steam_api64.rne present).
Progress so far (all general loader fixes, nothing RE4-specific):
1. First crash: RIP=0 call through a NULL pointer. The exe resolves ~370 Win32 exports by name via GetProcAddress that the loader lacked
   (console, registry, services, user32/gdi32, ntdll Rtl*/Nt*). Added `platform/win32_missing_exports.inc` + `_table.inc` (included from loader.c):
   proper GetConsoleMode/GetConsoleOutputCP/GetConsoleCP/MulDiv/RtlInitUnicodeString/RtlInitString/etc., safe `return 0` stubs for the rest.
2. Next stop: the game calls ExitProcess(204) very early (after one VirtualAlloc of 0x3d0900 bytes RWX and RtlAddFunctionTable, before D3D12).
   Disassembly of the guest code around the exit (BEER_EXIT_DUMP=<dir> dumps code around the exit callers; BEER_VM_LOG=1 logs VirtualAlloc)
   shows a normal exit path reading a stored status 204, i.e. a deliberate failure decision inside the game, no further API calls before it.
3. Suspected cause: `IsProcessorFeaturePresent` always returned 0 (RE4R wants SSE4.2/AVX/AVX2). It now reports the host CPU's real features
   (winnt.h PF_* numbers). This change is built but NOT yet verified against RE4 (the verification run was interrupted).
Next steps when resumed: run re4.exe again; if still ExitProcess(204) check other CPU probes (GetSystemInfo, cpuid leaf use, XState / GetEnabledXStateFeatures,
IsProcessorFeaturePresent PF 40/41 callers), then DXGI/D3D12 bring-up as for RE8 (re4 imports d3d11.dll + dxgi.dll only, d3d12 is loaded dynamically from ./D3D12/D3D12Core.dll).
New diagnostics: loader.c prints stack/regs on the first low-RIP fault, BEER_EXIT_DUMP, BEER_VM_LOG.

### Pop-in investigation, mechanism found but cause still open (2026-10-25, late)
Good/bad frame pairs (camera moved ~1 mm) show: exactly one floor draw list flips, ExecuteIndirect args list of 43 meshlet draws (768 indices each,
PSOs 04be3b67 depth pass + 1130bacd G-buffer) with GPU count 0 (bad) vs 10 (good); a second light-volume draw (PSO 2a58644e/ac4081fb, 2226 indices,
count 0 vs 65535) flips too. All other lists are identical. For the floor list the compaction INPUT already has instanceCount (inst&1) = 0 for all 43
records in the bad frame and 1,0,1,0,... (10 visible) in the good frame, before the first classification dispatch, so the per-meshlet visibility is produced
upstream: not by 4c024a9c classification, 980a49dd reset (its table covers other offsets), compaction, or light culling (all CPU-replayed correct). It reaches the args buffer through
the many tiny copy dispatches 31b662b4 from CPU-prepared data, i.e. the game's CPU decides per-meshlet visibility.
The CPU reads GPU data back every frame (BEER_BD12_RB_LOG / BEER_BD12_RB_DUMP): a 16 KB buffer of camera-inside flags (d51baaf2 output, identical in good and bad frames)
and a 1 KB buffer written by tiny pixel shaders (store_raw u0[objectId*4] = 1 or 65535 from a flat-interpolated object id: occlusion-proxy visibility feedback);
the 1 KB buffer is ALL ZERO in both frames. Whether that is expected (the proxies it covers may be inactive in this scene) or a missing pixel-shader UAV write
on our side is the best remaining lead: check that fragments of proxy draws with UAV stores (PS 55633dc3, 7f35670b, b2af2f17; PSOs 0aa7ff08, bbfb4991 (26 draws/frame), 3e310aa0)
actually execute and write. Other candidates: depth-test-vs-UAV-write ordering for those pixel shaders (D3D writes UAVs for fragments that fail depth), and readback latency.
Tools added: BEER_BD12_RB_LOG, BEER_BD12_RB_DUMP, BEER_BD12_CAPTURE_DRAWS (see earlier notes).

### FIXED: RE8 meshes/floor/characters popping in and out (2026-10-25)
Cause: GPU occlusion culling by proxy rendering. Tiny pixel shaders (forceEarlyDepthStencil, no colour target, depth test GREATER_EQUAL without write, 4x MSAA depth)
draw per-object bounding boxes and store 1 into the draw-argument buffer's instanceCount where the proxy passes depth. Boxes hugging the floor/characters resolved
their coplanar depth comparison differently from D3D hardware, so whole batches were marked invisible for tiny camera moves. All culling/compaction/light shaders had been
CPU-replayed and were correct; the bug was only in the proxy depth test.
Fix: `bd12_graphics.c` makes pipelines of that shape (no render target, depth test without write, pixel shader with UAV bindings) always pass depth (conservative; only the
occlusion-culling optimisation is lost). Default on, `BEER_BD12_PROXY_ALWAYS=0` disables. User verified: "works perfectly".
Possible refinement later: find why the proxy depth compare differs (depth bias/precision/MSAA depth, VS position invariance) and restore real occlusion culling.
- Follow-up (2026-10-25): tried `BEER_BD12_PROXY_BIAS=<n>` (depth-bias the occlusion proxies toward the camera instead of always passing, n ULPs; opt-in, default off).
  The user reports the pop-in returns whenever the always-pass behaviour is off, so ties are not the whole story; the always-pass default stays. Root cause of the
  differing proxy depth comparison is still unknown (candidates: SV_Position invariance/FMA contraction between the proxy VS and the geometry VS, 4x MSAA depth with forced
  early depth + UAV stores, sample-position/rasterisation differences). Revisit later; current behaviour is correct but without proxy occlusion culling.

### (history, superseded) Mouse buttons in RE8 (2026-10-25) — button storage order fix
Fixed: button storage order. DirectInput numbers mouse buttons left, RIGHT, middle but the loader stored X11 order (left, middle, right), so DirectInput polled
state and buffered events swapped right and middle. Buttons are now stored by DirectInput index (`di_index[] = {0,2,1}` in loader.c) and the MK_* flags follow.
Verified with BEER_INPUT_DIAGNOSTICS=1 + BEER_MESSAGE_DIAGNOSTICS=1 for a right click: X11 button 3 -> WM_RBUTTONDOWN (0x204) taken by the game's message loop,
WM_RBUTTONUP (0x205), raw input flags 0x0004/0x0008 read through GetRawInputData, and DirectInput GetDeviceState reports `00 80 ...` (right slot) for the whole press (~15 polls).
All three channels deliver right click correctly, yet RE8 does nothing with it (menus do not close, photo frame cannot be put back); left click works on UI buttons only.
User observation: with the game's "invert mouse buttons" setting, right click acts as the primary click on buttons and left then does not act as cancel, i.e. the game's
secondary/cancel action never fires regardless of which physical button. Not yet explained. Ideas: game waits for another message (WM_CONTEXTMENU 0x7B / double-click / capture state),
reads raw `ulRawButtons` or another field of RAWMOUSE for held state, or gates secondary buttons on a state we do not provide (GetCapture/GetCursorInfo/foreground state).
Also note: in the rebind screen middle/X1/X2 did not register either, i.e. every non-left button.
Diagnostics: take-message log now always logs mouse button messages (0x201-0x20e), `buttons held` log unlimited for non-left buttons.

### Rare corruption after the first cutscene (user report 2026-10-25) — suspected fix applied, unverified
Symptom: after the opening cutscene at the road crash, lighting was badly wrong and the pause menu showed old "skip cutscene" text mixed in; a restart fixed everything.
Only happens when reaching that point from a fresh start (several minutes), not reproducible on demand. Looks like stale (uncleared) texture contents.
Suspect: an earlier perf change made committed IMAGE heaps skip the zero fill (`bd12_heap_create_unzeroed`). D3D12 zero-initializes committed resources and games rely on it;
device memory recycled after the cutscene's resources are freed can contain old pixels. Change: committed images are zero-filled again (`bd12_image.c`);
`BEER_BD12_NO_IMAGE_ZERO=1` restores the old behaviour. Watch for loading stutter (each heap zero fill is ~0.6 ms); batching the fills is the follow-up if needed.
If the corruption recurs: note exactly what was on screen, and re-run with `BEER_BD12_PROF=1` to see heap-create cost; also consider DiscardResource/ClearRenderTargetView semantics (DiscardResource is currently a no-op).

### FIXED: progressive flicker -> bland frames -> garbage UI after a few minutes of play (2026-10-25)
Cause: buffer-view cache leak. RE8 binds slices of ring buffers at a new offset every frame; BD12 cached a VkBufferView for every distinct (format, offset, range) and
never freed any. After ~520,000 views the driver returned VK_ERROR_OUT_OF_DEVICE_MEMORY (-2) for further views (log: `[BD12 VIEWS] created=521621 failed=... last=-2`), shaders
then read nothing, culling/lighting data went missing and the picture degraded (also seen as corrupted pause-menu text).
Fix (`bd12_descriptors.c`): (1) heap SRV/UAV buffer descriptors no longer create views when written; the view is looked up when a draw resolves the descriptor
(`d->format`, `d->source_buffer`, offset, range); (2) cached views carry `last_use` (device epoch, advanced once per presented frame in `dl_present`) and `pinned`;
when a buffer holds >= 4096 views, those unused for 16 frames are destroyed and the cache is compacted/rehashed; on a creation failure idle views (2 frames) are freed and
creation is retried; (3) ranges are floored to a whole number of texels (Vulkan requirement); (4) the bindless heap mirror uses pinned views. `BEER_BD12_VIEW_LOG=1` prints counts/failure codes.
User verified a long session stays stable and screenshots look correct.
Earlier "rare corruption after the cutscene" was most likely this same leak. Committed images are still zero-filled (kept: matches D3D12 semantics).
Other findings this session: a one-off `device lost` at startup (not reproduced in 4 follow-up runs); the machine's swap was full during the long test (gnome-shell ~4 GB), unrelated to the loader.

### (history, details kept; summary is in the canonical section) RE8 mouse gameplay actions — cursor/viewport gate isolated (2026-10-25)
Symptom: left/right click ignored for aim/fire/cancel in gameplay and menus (UI buttons clickable); keyboard (incl. Esc) works; mouse look works.
Verified correct (all via opt-in diagnostics, see below):
- X11 -> WM_*BUTTON*, WM_INPUT (RAWMOUSE usButtonFlags) and DirectInput state all carry the buttons.
- RE8 default mouse backend is RAW input (factory 0x14460e460: config [g+0x5ac]=5 "auto" -> [g+0x5a8]=2 = raw wrapper class B vt 0x1472c7ec8). DI mouse wrapper (class D, vt 0x1472c7ea8, update 0x14460f4d0) is never selected, same as real Windows would.
- Raw wrapper accumulates flags at [B+0x44], per frame f670 (0x14460f670) turns them into held bits at [B+0x60]; copied to mouse state [A+0x120] (A = mouse device, f460 0x14460f460 is its poll); edges at +0x128/+0x12c computed by 0x1445fc560; merged (0x1445fc6e0) A -> group -> global input state dst (+0x124 held, +0x128 pressed, +0x12c released, +0x130 repeat). In gameplay the global dst+0x124 shows 2 for RMB and 1 for LMB, so the game's final input state IS correct. The failing part is above that (action/binding layer) or game-state gating, not delivery.
- Lost clicks possible when down+up land in one frame (raw f44=0003) but holds are fine.
Fixes made (faithful to real DirectInput, did not change the symptom): GetDeviceState rejects size != data format size (game probes mouse/keyboard with 272-byte joystick buffers); GetCapabilities reports DIDC_ATTACHED and real device types (0x0112 mouse, 0x0413 keyboard); EnumObjects now really enumerates objects (callback was never invoked); GetProperty(DIPROP_GUIDANDPATH) fills GUID/path.
Ruled out: input hooks (game installs none), GetAsyncKeyState/GetKeyState polling, XInput pad (reports disconnected), ClipCursor/SetCursorPos/ShowCursor/SetCapture (game never calls them), foreground/active window answers, QPC.
Open ideas: action-layer binding/context gating (cancel via Esc also fails, so maybe not mouse-specific), game script state stuck (e.g. tutorial/lock), per-button hold timers (A+0x134/+0x138 use [g+0x350] frame delta which is 0 and unused, wall-clock path is used), ring-buffer of per-frame device snapshots at [rsi+0x3b0].
Diagnostics added (all env gated, guest code patching is DIAGNOSTIC ONLY): BEER_PEEK_OBJ=1 (hooks 0x14460f670/f4d0/f460/0x1445fc6ed, prints raw/mouse/merged state), BEER_WATCH_BUTTONS=1 (+BEER_WATCH_GLOBAL) page-protect watch logging RIPs, BEER_CALLER_DUMP / BEER_MODULE_DUMP / BEER_MODULE_RANGE / BEER_PTR_SCAN (dump guest code to files), BEER_DI_NO_ENUM=1, BEER_INPUT_DIAGNOSTICS=1 extra DI stub/caller logs.

### (history) Mouse actions: later checks (2026-10-25)
Also fixed: GetSystemMetrics now returns realistic values (SM_MOUSEPRESENT=1, SM_CMOUSEBUTTONS=5, wheel present, 1 monitor...); WM_INPUT wParam is RIM_INPUT(0) while focused (was always RIM_INPUTSINK(1) because the game registers RIDEV_INPUTSINK).
Measured: input update 120/s, edge calc 120/s, merge 240/s (1 poll/frame). Global input state shows RMB=2/LMB=1 correctly in gameplay. The action wrappers at 0x1415ae7xx-ae9xx consume that state through the VM boundary.

Action-trace follow-up, in chronological order:
1. A left click on a UI control reaches the managed `pressed` wrapper and resolves mask `1`, with callers at `0x14066f1e9` and `0x14189a6cb`. Repeated right clicks in a menu do not query an RMB-bound action, so right-click-to-close was not a reliable test of gameplay aim.
2. RE8's device edge computation receives RMB correctly (`previous=0, current=2, pressed=2`) and LMB-while-RMB-held correctly produces `current=3`. Raw Input delivery and edge generation are therefore correct.
3. Armed-gameplay tracing shows the shared resolver preserves aim fallback `2` as mask `2`; there is no LMB/RMB swap. The held predicate repeatedly reads global held value `2` for mask `2`, yielding `match=1`. Device identity/capabilities, saved bindings, action-mask resolution, and the final held-bit comparison are not the cause.
4. The rejecting precondition is RE8's cursor-inside-active-viewport gate at `0x1445fce90`. This build's mode getter returns `0x2101` (effective mode `1`), for which RE8 requires that viewport test before accepting the otherwise-successful action predicate. Earlier trace output incorrectly labelled the first byte of the mode object (`8`) as the effective mode.
5. `BEER_RE8_CURSOR_GATE_BYPASS=1` is a version/signature-guarded opt-in patch that makes only this viewport predicate return true. User verification with an equipped weapon confirmed that aim/fire work when it is enabled. This isolates the root cause to Beer's cursor-coordinate/active-viewport contract, not button delivery. The bypass is the currently verified workaround; the proper general fix is still to make the cursor/viewport state satisfy RE8 naturally, then remove the RE8-specific patch.

Instrumentation notes: `BEER_RE8_ACTION_TRACE=1` traces raw edges, merges, resolver masks, and held/pressed/repeat predicates. One experimental post-call predicate hook crashed because it relocated a relative conditional branch into a trampoline; those unsafe hooks were removed. Current entry probes are branch-safe. An earlier edge probe forwarded saved RAX while labelling it R8D; hook ID 8 now explicitly forwards saved R8. All action probes and the cursor-gate bypass are executable-signature guarded and off by default.

Defensive fix (not the RE8 root cause): raw-input handles were just `(ring index + 1)` and `store_raw_input` unconditionally overwrote that 256-entry ring. The independent 1 kHz native pump could therefore replace a packet referenced by an already-queued WM_INPUT before it was consumed. Raw packets now occupy stable slots until a successful RID_INPUT copy; queue failure releases its slot, and unbuttoned motion is dropped rather than overwriting an action edge when slots are exhausted. Unit coverage distinguishes coalescible raw motion, wheel packets, and button transitions. Later RE8 tracing proved held LMB/RMB bits reach the game's final global input state, so this correctness change did not resolve the action-layer failure.

Device identity follow-up: added coherent `GetRawInputDeviceList` and `GetRawInputDeviceInfoA/W` contracts for the same synthetic mouse and keyboard handles carried in `RAWINPUTHEADER`. Raw Input and DirectInput now use the same Beer-owned HID paths, and mouse capability reporting consistently exposes five buttons through Raw Input, DirectInput, and `SM_CMOUSEBUTTONS`. User verification showed this did not resolve RE8's action-layer rejection; device identity/capability probing is ruled out for this symptom.

Steam async-read lifecycle follow-up: `steam_utils_get_api_call_result` cleared every completed call record. For `RemoteStorageFileReadAsyncComplete_t` that is premature: the completion result only announces the ready range, and the game must subsequently call `FileReadAsyncComplete` to copy the bytes. The cleared record made that transfer fail. Read-call records now survive result retrieval and are consumed only by a successful `FileReadAsyncComplete`; write results retain the old one-phase lifecycle. This is a concrete path by which persisted action/keybind data could fail to load while raw input and UI hit-testing remain healthy; gameplay verification is pending.

### Steam ownership / DLC (2026-10-25) — FIXED
Cause of RE8 missing the third-person perspective, extra difficulty and many options: our built-in ISteamApps answered false to everything (BIsSubscribed, BIsDlcInstalled, GetDLCCount=0). No network involved. Now ISteamApps reports ownership from files next to the game: steam_emu.ini [Settings] AppId and [DLC] list (DLCUnlockall=1 unlocks all), steam_settings/DLC.txt, steam_settings/configs.app.ini [app::dlcs], steam_appid.txt. Implemented BIsSubscribed, BIsSubscribedApp, BIsDlcInstalled, GetEarliestPurchaseUnixTime, GetDLCCount, BGetDLCDataByIndex, BIsAppInstalled, GetAppInstallDir; unimplemented slots log under BEER_STEAM_DIAGNOSTICS=1. RE8 enumerates all 6 DLC ids from its steam_emu.ini. User confirmed the missing options/perspective/difficulty now appear.

### New RE8 reports (user, 2026-10-25, not yet investigated)
1. **Audio "blip"**: occasionally a loud short pop/blip in the audio during play. Not reproducible on demand yet. Suspects: PipeWire/Pulse backend buffer underrun or a stale/overrun ring buffer (BEER audio bridge for DirectSound/waveOut/FMOD output), a buffer submitted with wrong length, or a timing hiccup when the loader pauses (shader compile, loading). Next step: reproduce while running with audio diagnostics (`[AUDIO]` log lines, BEER_AUDIO_* env if present) and note what the game was doing at the time (loading, cutscene change, menu); check for xruns in `pw-top`/`journalctl --user -u pipewire` at the same moment.
2. **Missing texture on a haystack** (single object): in the snowy swamp area (screenshot `/home/abhineet/Pictures/Screenshots/Screenshot From 2026-10-25 20-47-18.png`, 117 fps) a hay-stack-like object renders as a flat dark blue-grey shape with ragged edges, with no material/texture (looks like unlit fallback or an unbound/black texture slot). Only one instance seen. Suspects: a texture that failed to stream/upload (zero-filled/never initialised image, view GC, mip streaming race), a descriptor resolving to a null/default view, or a shader permutation that failed to translate. Next step: when it reappears, capture the frame (`BEER_BD12_CAPTURE_RT=1` with `BEER_BD12_TRACE_FILE` touch) and check `[DROP]`/`BD12_DROP` counters, `BEER_BD12_VIEW_LOG=1` view failures, and whether the same object is fine after moving away and back (streaming) or permanently black (shader/descriptor).
Other: user notes some performance optimisation is still wanted (deferred).

### Sekiro / D3D11: plan for a BD12-style Vulkan mapping ("BD11"), started 2026-10-25
State today: Sekiro boots to the title screen (after the X11 fix below) on the OLD D3D11 path: `graphics/d3d11/d3d11_impl.c` (6.5k lines) plus `renderer/vulkan/vulkan_indexed_renderer.c` (a "typed shader / indexed draw" renderer that recognises specific shaders, not a general D3D11 implementation). That is the same dead end BD12 replaced for D3D12. Fix made now: `XSetInputFocus` was sent to a window that was only *requested* to map (X `BadMatch`, process killed). `platform/xwayland_backend.c` now has a `viewable` flag set only on MapNotify, and a non-fatal X error handler (logs `[XWAYLAND] ignored X error ...`).
Goal: a general D3D11 -> Vulkan layer reusing the BD12 core, like D3D11On12/DXVK in spirit but on our own foundation. Reuse from `graphics/d3d12v/`: device/queue/fence/timeline sync (`bd12_device.c`), VA/BDA buffers and heaps, images and format table (`bd12_image.c`, `bd12_formats.c`), descriptor machinery and per-draw resolution (`bd12_descriptors.c`, `bd12_bind.c`), DXBC -> SPIR-V through vkd3d-shader and DXIL via dxil-spirv (`bd12_translate.c`, `bd12_pso.c`), GENERAL image layouts (no per-resource layout tracking needed), dynamic rendering, buffer-view GC, capture/trace tooling (`bd12_capture.c`).
D3D11 specifics BD11 must add (this is the real work): (1) immediate context with implicit synchronisation: record into a BD12 command list and submit on Flush/Present/blocking Map/readback (fences give completion); (2) fixed binding model (VS/PS/GS/HS/DS/CS stages x 14 CBV, 128 SRV, 16 samplers, 8-64 UAV): one *universal root signature* per stage set and per-draw descriptor copies into a ring heap from the currently bound views; (3) state objects (blend / depth-stencil / rasterizer / input layout / sampler) -> pipeline cache keyed by shader pair + input layout + states + render-target/depth formats, built asynchronously where possible; (4) Map/Unmap semantics (DISCARD/NO_OVERWRITE renaming ring for dynamic buffers, staging for STAGING usage, UpdateSubresource, CopyResource/Region, ResolveSubresource, GenerateMips); (5) **deferred contexts and command lists** (Sekiro uses them: the trace shows `Unmap ... deferred=1`): record a compact command stream and replay it onto the immediate context at ExecuteCommandList (D3D11 semantics: state is reset after replay unless RestoreDeferredContextState); (6) views: SRV/RTV/DSV/UAV over buffers and textures (arrays, cube, mip ranges, typed/raw/structured buffers, append/consume counters), IA stream-out is probably unnecessary; (7) DXGI swap chain on the existing Vulkan presenter (flip model, GetBuffer, ResizeBuffers, fullscreen state contract); (8) queries (occlusion/timestamp/disjoint) and predication; (9) format/feature-level reporting (11_0 first, 11_1 optional), `CheckFeatureSupport`.
Milestones: M1 device, swap chain, buffers/textures/views, clears, one VS+PS draw through the universal root signature (prove translation + binding on the title screen); M2 state objects + pipeline cache + all update/copy paths; M3 deferred contexts / command lists; M4 compute + UAV + indirect draws; M5 queries/predication, mips, resolve, tessellation/geometry only if Sekiro needs them; M6 performance (descriptor ring reuse, draw batching, async PSO). Keep the old path selectable (`BEER_D3D11_LEGACY=1`) until BD11 reaches parity, then delete it and the typed-shader renderer. Test plan: Sekiro title screen -> menu -> in-game, with BEER_BD12_CAPTURE_RT-style pass dumps and the existing trace flags adapted for BD11.
First data to gather before writing code: log every D3D11 method Sekiro calls (count) and every shader stage/feature it creates (compute? geometry/hull/domain? UAVs? stream-out? deferred contexts: yes), so M1-M5 are scoped to the real API surface.

### Sekiro D3D11 API usage measured at the title screen (BEER_D3D11_CALL_STATS, 2026-10-25) — scopes BD11
New tool: `BEER_D3D11_CALL_STATS=<file>` wraps the device/context vtables of the current D3D11 implementation with counting stubs and rewrites `<file>` every 5 s as `table slot count` lines (slot -> name by the standard D3D11 vtable order; device 43 slots, context 115).
Result after ~75 s (boot to title screen): **everything goes through deferred contexts**: `CreateDeferredContext` 19, `FinishCommandList` / `ExecuteCommandList` ~35.7k each; state setting dominates the call counts (OMSetBlendState 33k, PSSetShaderResources 30.6k, RSSetViewports 27.8k, OMSetRenderTargets 27.7k, IASetIndexBuffer 27k, IASetVertexBuffers 24.4k, RSSetScissorRects 22k, OMSetDepthStencilState 21.4k, VSSetConstantBuffers 21.3k, PSSetSamplers 14.8k, RSSetState 13.6k, IASetInputLayout 12.7k); work: `DrawIndexed` 21.3k, `Draw` 3.1k, `Map`/`Unmap` 24.4k (dynamic data written into deferred contexts), `UpdateSubresource` 4.7k, `ClearRenderTargetView` 3.2k, `ClearDepthStencilView` 1.6k. Creation: 13.5k `CreatePixelShader` + 8.7k `CreateVertexShader` (the engine compiles shader variants constantly: a shader/PSO cache is mandatory), `CreateBuffer` 4.7k, `CreateInputLayout` 1.5k, `CreateTexture2D` 1.2k, `CreateShaderResourceView` 2.3k, rasterizer/blend/depth states 224/162/78 (create-and-dedupe), samplers 46. Queries are used heavily: `CreateQuery` 31k, `CreatePredicate` 1k, `Begin` 1.6k, `End` 6.3k, `GetData` 7.8k (occlusion/timestamp/disjoint: need a real query pool implementation, GetData polling must not stall). Also created: hull 73, domain 88, geometry 28 shaders (tessellation/geometry exist; the stage-setters are called 8.9k times, mostly with NULL), compute 100 + UAV 108 (compute is used). Not seen at title: Dispatch, instanced/indirect draws, stream-out, GenerateMips, ResolveSubresource, CopyResource/CopySubresourceRegion, 3D textures (5 only).
Consequences for BD11 design: (1) **deferred contexts are the main path, not an add-on**: recording must be cheap (compact command stream with state deltas), and ExecuteCommandList must replay efficiently on a worker-friendly path; (2) a *shadow state* tracker (per context, with dirty bits) is needed so that consecutive redundant Set* calls (very common here) cost nothing; (3) pipeline/PSO cache keyed by (VS,PS,[HS,DS,GS],input layout hash,blend,depth,raster,RT/DS formats,topology), with persistent cache on disk; (4) Map/Unmap on deferred contexts must write into per-list upload memory (D3D11_MAP_WRITE_DISCARD semantics) that is consumed at replay; (5) queries: occlusion via VkQueryPool (precise or boolean), timestamp + disjoint via timestamp pool, predicates; keep `GetData` non-blocking (return S_FALSE until the pool result is ready).

### BD11 architecture decisions after reading the existing code (2026-10-25)
- **Do not reuse the old `graphics/d3d11/d3d11_impl.c` object model.** It was shaped around the typed renderer: 4 vertex buffers, 8 constant buffers/SRVs/samplers per stage, a handful of command types, software-rasteriser leftovers. BD11 is a new module `graphics/d3d11v/` (bd11.h, bd11_com.c device/objects, bd11_ctx.c context + deferred recording, bd11_state.c shadow state + pipeline cache, bd11_query.c). The old DXGI fake in `loader.c` (`dxgi_CreateSwapChain`, `impl_D3D11CreateDevice`, `init_d3d11_fake`) is the integration point: BD11 supplies device/immediate context/swap chain; the legacy path stays behind `BEER_D3D11_LEGACY=1` until parity.
- **Backend = BD12's C API used like a D3D12 application would** (`bd12_device_create`, committed buffers/images, descriptor heaps, command lists/allocators, queue + fences, `bd12_graphics_pipeline_create`, `bd12_cmd_*`, query helpers, `bd12_cmd_set_render_targets`...). `beer_d3d12_translate_shader()` already turns DXBC (SM4/5 register model, no spaces) into SPIR-V with deterministic set-0 bindings and cached results; that is exactly the D3D11 register model, so no root signature is needed for translation; the D3D11 binding tables map onto one canonical BD12 root signature per pipeline stage set (tables for 14 CBV / 128 SRV / 16 sampler per stage, 8 UAV for PS/CS), with per-draw descriptors copied into a ring `BD12DescriptorHeap` from the currently bound views.
- **Synchronisation/layouts:** D3D11 has no resource barriers. Keep every image in GENERAL layout (valid for attachments with dynamic rendering) and insert a conservative global memory barrier at pass ends, dispatches and copies (`bd12_cmd_global_barrier`); optimise later with per-resource last-writer tracking.
- **Gaps in BD12 that BD11 needs (extend BD12, do not fork):** graphics pipelines only take VS+PS (`BD12GraphicsPipelineDesc`): add hull/domain/geometry stages + `VK_PRIMITIVE_TOPOLOGY_PATCH_LIST` (Sekiro creates 73 HS / 88 DS / 28 GS shaders; `tessellationShader`/`geometryShader` device features must be enabled); stream-out is likely unneeded; blend/depth/raster/stencil/sample-mask/logic-op already exist in the pipeline desc; extra vertex buffer slots up to 16 exist.
- **Presentation:** reuse `bd12_com_set_image_presenter(beer_present_bd12_image)` (`loader.c`) so BD11 presents a BD12 image through the same Vulkan presenter.
- **First M1 target:** device + immediate/deferred context objects with shadow state, buffers/textures/views, clear + one VS+PS indexed draw on the Sekiro title screen via deferred-context replay, with trace/capture hooks equivalent to BD12's (`BEER_BD11_TRACE`, capture reuses `bd12_capture_*`).

### BD11 milestone 1 reached: Sekiro title screen renders through D3D11-on-BD12 (2026-10-25)
Code: `graphics/d3d11v/` = `bd11.h` (types), `bd11_obj.c` (COM plumbing, IID rules, buffers/textures/views/shaders/states/samplers/queries, ID3D11Device vtable), `bd11_dev.c` (device, immediate command-list rotation over 3 allocators, retire timeline/submit, deferred destruction), `bd11_ctx.c` (ID3D11DeviceContext for immediate AND deferred contexts, shadow state, op recording/replay, PSO cache, descriptor resolution, draws/clears/copies/updates/Map), `bd11_swap.c` (IDXGISwapChain over one backbuffer texture + presenter, IDXGIDevice). BD12 changes: `BD12CmdList.resolve_hook` (+`resolve_user`) lets a client supply the set-0 descriptor set instead of a root signature; `bd12_allocate_descriptor_set()` exported; `bd12_com_get_image_presenter()`. Makefile: `graphics/d3d11v/%.o` rule (same ABI flags as BD12 + `-fno-strict-aliasing`) and the four new objects. Loader: `impl_D3D11CreateDevice`, `impl_D3D11CreateDeviceAndSwapChain` and `dxgi_CreateSwapChain` route to BD11 unless `BEER_D3D11_LEGACY=1`; `beer_dxgi_factory()/beer_dxgi_adapter()` exports for GetParent.
Design as built: every context method builds a `B11Op`; immediate contexts execute it (apply shadow state, then GPU work), deferred contexts apply it to their own shadow and record it (objects retained); `ExecuteCommandList` replays through the immediate path (default state before/after unless RestoreContextState). Draws: pipeline from DXBC via `bd12_pso_create_graphics(BD12PsoDesc)` (cache keyed by shader hashes + layout + blend/depth/raster hashes + topology class + RT/DS formats), render targets/viewports/scissors/VB/IB/topology/blend factor/stencil ref only when dirty, descriptor set built per draw in `b11_resolve_hook` straight from the shadow state (CBV/SRV/UAV/sampler per stage register; null bindings use VK_NULL_HANDLE or a zero constant buffer). Resource hazards: one tracked `BD12_STATE_*` per texture, transitions emitted on use (RTV=RENDER_TARGET, DSV write/read, SRV=PS|NON_PS resource, copy src/dst, present=COMMON); a resource bound for writing is unbound from SRV/UAV slots like D3D11 does. Dynamic buffers: host-visible ring of backings renamed on Map(WRITE_DISCARD), per-backing in-flight serial; deferred Map uses scratch memory and Unmap records a ranged `BUFFER_WRITE` op (discard: up to the last non-zero byte; no-overwrite: diff against the current backing). Textures: BD12 images, initial data and UpdateSubresource through upload buffers, staging textures as host-visible buffers.
Verified on the Sekiro title screen: boots, 60 fps (vsync-limited), ~18 draws/frame, 0 skipped, no validation errors; a captured frame (BEER_BD12_CAPTURE_RT=1 + BEER_BD12_TRACE_FILE touch works unchanged on BD11 command lists) shows the SEKIRO / SHADOWS DIE TWICE logo being drawn (partially revealed at the capture instant). New env vars: `BEER_BD11_STATS=1` (every 120 presents: draws/skipped/clears/updates/buffer writes/lists/ops), `BEER_BD11_TRACE`, `BEER_D3D11_LEGACY=1`.
Not implemented yet (logged once when hit): tessellation (HS/DS bound => draw skipped, `[BD11] tessellation shaders bound`), compute `Dispatch`, `CopyStructureCount`, `ClearUnorderedAccessView*`, `GenerateMips`, `ResolveSubresource`, indirect draws, `DrawAuto`/stream-out, queries (return "complete/visible" immediately), predication (ignored), `Map` of GPU-only textures, Get* state getters except `OMGetRenderTargets`, geometry shaders in the pipeline (stage ignored), MSAA paths, depth-stencil SRV reads of stencil, 1D/3D render targets untested. Performance: PSO creation is synchronous on first use (hitch), each Present waits for the GPU (`b11_flush(dev,1)`) because the presenter needs the image idle.
Next: look at the live game and the remaining captures (background layers), then M2 items (queries, GenerateMips, UAV clears, resolve, compute) as Sekiro reaches them; then tessellation/geometry stages in BD12 pipelines.

### Open issues list (as of 2026-10-25)
1. (done) Mouse actions fixed by sending WM_NCHITTEST/answering HTCLIENT; verified by the user, debug code removed.
2. Ambient/indirect lighting too dark (flashlight/dark scenes) — game CPU likely skipping light-volume draws.
3. (done 2026-10-28) Occlusion-proxy culling restored: root cause was missing Invariant on SPIR-V positions; workaround removed.
4. Rare startup stall right after swapchain creation (seen ~2 times in dozens of launches) and rare device loss at startup.

### FIXED: stale/obstructing flashlight shadows (2026-10-25)
Symptom: shadows from earlier frames (loading-screen branches, a fence already passed) stayed in the flashlight beam, sometimes as one large square shadow blocking most light.
Cause: `cl_clear_dsv` (bd12_com_list.c) passed D3D12 clear flags (DEPTH=1, STENCIL=2) to `bd12_cmd_clear_dsv` as if they were Vulkan aspect bits (DEPTH=2, STENCIL=4). Depth-only clears (flags=1, used for the 2048x2048 shadow maps) masked to nothing, i.e. shadow maps were never cleared; depth+stencil clears (flags=3) cleared depth only, stencil-only clears cleared depth instead. Fix: convert flags to Vulkan aspects explicitly. User verified: "perfect now".
Found with the new render-target / depth capture tooling: BEER_BD12_CAPTURE_RT=1 (+ CAPTURE_DIR, TRACE_FILE touch; BEER_BD12_CAPTURE_RT_SCALE, BEER_BD12_CAPTURE_RT_DEPTH_ONLY, BEER_BD12_CAPTURE_3D, BEER_BD12_CAPTURE_SRV_DEPTH, BEER_BD12_COPY_LOG) dumps every render pass's colour/depth targets as PPM; [SHADOWPASS] and [CLEARDSV]/[COPYIMG] logs.
Note: stencil is now actually cleared when games ask for it; if any new stencil-related artefact appears, look here first.
Also established (not bugs): final-image darkness is intended exposure (auto-exposure E=1/m clamped 0.04..0.167); scene is lit-by-flashlight only.

## Roadmap: overlay, manager and live tools (planning notes, 2026-10-25)
Goals (from the user): maximum compatibility for their favourite single-player games, easier debugging, and above all an overlay plus accessibility / ease-of-use features: resource usage, a manager app that launches games and controls the loader, Cheat-Engine-style memory access, an upscaler override (DLSS) and live tweaks such as flashlight intensity. The user plays no online games, so memory tools are single-player only.

### Feasibility and expected cost (estimates, not measured)
| Feature | Feasibility | Cost |
|---|---|---|
| Overlay (FPS, graphs, menus) | Easy: we own the Vulkan present and the X11 input, so draw the UI right before present and swallow input while open. No injection. | ~0.2-0.5 ms/frame while visible, ~0 when hidden |
| Resource usage | Easy: GPU timestamps, per-pass capture, draw/dispatch counters and drop counters already exist; VRAM via VK_EXT_memory_budget; GPU load/temp/power via NVML (dlopen); CPU/RAM via /proc | < 1% polled at 1-2 Hz |
| Manager server | Easy: local unix socket (or localhost websocket), JSON messages, own thread, token if exposed to LAN | negligible (event driven) |
| Live settings | Mostly easy, BUT many options are read once through getenv; hot paths must read a cached settings struct instead (also remove repeated getenv in hot paths added during debugging) | 0 once done properly |
| Memory read/write/scan/freeze | Easy: guest memory is in our own address space. "What writes this address" is possible with the page-protect + single-step watch and code-patch hooks already prototyped (BEER_WATCH_*) | scans = transient CPU spike on a worker thread; watches are slow while armed (opt-in, short) |
| Flashlight / exposure / brightness | Two ways: (a) patch the value in game memory (needs a per-game address), (b) generic draw-time constant override keyed by (shader hash, constant buffer register, offset); all CBVs are already resolved at bind time. Final-image brightness/gamma can be applied in the overlay pass. Note: auto-exposure is E = 1/m clamped to 0.04..0.167 (see exposure findings) | very low |
| DLSS override | Hardest. Only for games that already ship an upscaler (FSR2/3, XeSS) because DLSS needs motion vectors + depth; replace the game's upscaler library with our own that feeds DLSS through NVIDIA's NGX Vulkan interface; we hold the VkImages so it is zero-copy. Frame generation is a separate, uncertain question. Licensing: do not ship NVIDIA libraries. libnvidia-ngx.so.1 exists on this machine (driver / Steam runtime overrides); still to verify: whether the DLSS model library (nvngx_dlss) is available natively or only as Windows nvngx_dlss.dll in some game folders | upscaler's own cost (~1-2 ms at high res), our glue negligible |

Rules: every feature off by default and zero cost on hot paths until enabled; invasive tools (memory watches, code hooks) are explicit short opt-in sessions.

### Manager design (two parts)
1. Manager app (separate process): game library + per-game profiles (exe, prefix, audio backend, upscaler/graphics options); builds the launch command (replaces the long command with the hard-coded vkd3d library path and discovers paths itself); validates the setup, launches `loader`, monitors it, shows an exit summary (crash or not, average FPS, log link); turns the BEER_* diagnostic env vars into checkboxes; "collect debug bundle" (zip logs + captures); editor for steam_emu.ini / DLC lists (relevant: ISteamApps now reads it); live tuning sliders (flashlight intensity, brightness, FPS cap); telemetry graphs. Local web-page mode would also allow tweaking from a phone on the LAN (needs an access token).
2. Control channel inside the loader: unix socket per running game (e.g. $XDG_RUNTIME_DIR/beer/<pid>.sock), small JSON messages, a settings registry (name, type, range, default, live-applicable flag) from which the manager generates its UI, so new loader features need no UI work. The overlay is a second client of the same channel.
Technology suggestion: loader stays C; manager in Python+Qt (fast iteration) or Rust+Tauri (polished, light).

### Suggested order
1. Settings registry + control socket in the loader (including the getenv cleanup).
2. Tiny command-line tool (list / launch / set) as a proof.
3. GUI manager on top.
4. Overlay as a second client; then draw-time constant overrides (flashlight/exposure), memory tools, DLSS bridge (weeks, per game).
Open decision: start step 1 after the remaining bugs, or begin the manager now and return to the mouse issue later.

### RE4 Remake bring-up, session 2 (2026-10-25, after a reboot; games drive now at /mnt/56A4064AA4062CD5)
Still ExitProcess(204) very early, before any D3D/DXGI use, after a single VirtualAlloc(0x3d0900 = 4,000,000 bytes, MEM_COMMIT|MEM_TOP_DOWN, RWX) and many HeapAlloc calls of 32 KB / 64 KB / 256 KB (the stub's own dlmalloc-like allocator with a free-chunk cache, 0xCB/0xCC are its fatal codes: 0xCB = chunk allocation failed, 0xCC = assertion in the chunk carving code or a flag check).
Done: VirtualAlloc with a NULL address now returns 64 KiB-aligned bases and reserves in 64 KiB granules like Windows (general fix in platform/win32_virtual_memory.c; did not change the outcome). Ruled out: HeapAlloc zero fill (BEER_HEAP_ZERO=1), 64 KB-aligned HeapAlloc (BEER_HEAP_ALIGN=1), heap guards (BEER_HEAP_GUARDS=1, no overflow crash), no OOM (all HeapAlloc succeed).
New diagnostics: BEER_EXIT_DUMP_SPAN=<bytes before return> (bigger code dump), BEER_EXIT_DUMP_ADDR=hexaddr,hexlen (dump guest memory at exit into <dir>/exit_mem.bin), BEER_EXIT_STACK=1 (list image return addresses on the guest stack at exit), BEER_PATCH_BYTES="addr:hex;addr:hex" (patch guest code before it runs, to step past a check), BEER_VM_LOG now also logs HeapAlloc (first 300).
Findings: exit handler = routine at 0x14e8730e0 (runs atexit handlers then ExitProcess(status stored at 0x14ebcf010)); fatal(code) helper at 0x14e86ccb0; two 0xCC call sites at 0x14e86d7a1 (flag check `chunk[0x10] & 1`) and 0x14e86dca0 (carve check `size - (bin<<5) > r12`, r12 = 1 MB when bin != 0). Patching either one with BEER_PATCH_BYTES (14e86dc9e:eb0c, 14e86d79f:eb0b) still ends in exit 204, so the real fatal call site is elsewhere or the exit is requested by another caller; the guest stack at exit shows image return addresses +0xe8731ef, +0xe86de72, +0xe86cb53, +0xe86f29b, +0xf5312d4 (the entry/CRT bootstrap). Next: find who calls the exit routine (breakpoint-style hook on 0x14e8730e0 or 0x14e86ccb0 recording the caller), then the condition that leads there; also consider that the stub may be probing the CPU / environment (cpuid features, XState, SYSTEM_INFO, GlobalMemoryStatusEx) before its allocator init.
RE4 session 2, continued findings: the protected stub (image 0x140000000..0x14fe68000, entry 0x14fe64a50) is a Free Pascal program: exit code 204 = FPC runtime error 204 "invalid pointer operation" raised by its own heap manager (0xCB = 203 heap overflow). It runs a self-contained init (HeapAlloc of 32K/64K/256K chunks, one VirtualAlloc(4,000,000 RWX), GetSystemMetrics-like display query which triggers "XWAYLAND connected") and makes no GetProcAddress/file calls before dying. The guest stack at exit shows the call chain RunError(0x14e86cc70) <- 0x14e86cca3 <- 0x14e869c55 (code at 0x14e869c12 allocates `GetMem([obj])` through 0x14e86d1e0 then FillChar(0x14e85da20)); the object's size field is likely an uninitialised/garbage value (huge GetMem -> heap manager error), i.e. some value we return (or fail to return) is consumed as a size. Also: the stub's code is unpacked at runtime, so patches/hooks applied at load time are overwritten; install them lazily.
New general diagnostics: BEER_HOOK_LOG="hexaddr:displaced_bytes;..." + BEER_HOOK_LAZY=1 (install on first HeapAlloc) adds a register-saving trampoline that logs rcx/rdx/r8/return address of a guest function entry (displaced bytes must be an instruction boundary >= 14 and rip-relative free). First attempt crashed at the hooked entry (SIGSEGV RIP=0x14e86cc70): the displaced instructions or the page protection need a closer look (the code page may be re-protected/re-unpacked by the stub). BEER_EXIT_STACK_PTRS=1 dumps what the pointer-looking stack words point to at exit.
Next ideas: (1) fix the hook so it can log the GetMem size and its caller, (2) trace which API produced the size (candidates: GetSystemMetrics / EnumDisplaySettings / GetSystemInfo / GlobalMemoryStatusEx / GetWindowRect style results) and compare with real Windows values, (3) alternatively run the stub with a Windows-like process environment (steam_emu.ini / Goldberg settings next to the exe).

### RE4 bring-up, session 2 — real progress (2026-10-25)
Root causes found and fixed (all general loader fixes, RE8 re-verified at 120 fps afterwards):
1. The stub's Free Pascal heap error 204 was caused by OLEAUT32 BSTR functions being stubs that returned 0: SysAllocString/SysAllocStringLen/SysAllocStringByteLen/SysReAllocString/SysReAllocStringLen/SysFreeString/SysStringLen/SysStringByteLen are now implemented (BSTR = 4-byte byte-length prefix + UTF-16 + NUL; header carries the malloc base).
2. GetProcAddress on emulated *system* DLLs (user32, ntdll, advapi32, gdi32, shell32, ole32, oleaut32, comctl32, uxtheme, dwmapi, msimg32, shlwapi, shfolder, version, setupapi, win32u, comdlg32, imm32, winmm, hid, crypt32, psapi) now returns a harmless failing stub for exports we do not implement (ntdll Zw*/Nt* and D3DKMT*: STATUS_NOT_IMPLEMENTED; ole32/oleaut32/dwmapi/SHCreate*: E_NOTIMPL; others 0) instead of NULL; kernel32 and game-owned modules still return NULL. Delphi/FPC runtimes probe whole groups of optional exports and call members without re-checking.
3. Anti-debug probes of the protection stub implemented as on an undebugged Windows machine: CheckRemoteDebuggerPresent (FALSE), GetErrorMode (0), Wow64Get/SetThreadContext (FALSE), NtSetInformationThread/ZwSetInformationThread (STATUS_SUCCESS), FatalAppExitA. VirtualAlloc(NULL) returns 64 KiB-aligned bases (earlier fix).
New diagnostics: BEER_API_TRACE=1 (+BEER_API_TRACE_FROM=N) logs every guest->host API call with name and first four arguments (names also decoded for GetModuleHandle/LoadLibrary/GetProcAddress); BEER_HOOK_LOG fixed (zero the jmp displacement); crash handler prints a hex dump of the caller code; BEER_SLOT_NAMES=<hex slots>; running the loader under `gdb -batch -ex run` WORKS (only attach is blocked) and gives register/stack dumps at a SIGSEGV that the loader's own handler misses.
Current state: the stub now runs its whole startup (heap, strings, SHGetFolderPath for ~20 CSIDLs, LoadLibrary of comctl32/gdi32/shell32/dwmapi/uxtheme..., IsAppThemed, anti-debug probes, timing loops) and then segfaults inside its own Move routine (guest 0x14e85d7d4) copying 0x40 bytes from source pointer 0xFFFFFFFFFFFFFFFF into a freshly allocated WideString: a UNICODE_STRING-like local (u16 Length at rbp-0x18 = 0x40, buffer pointer at rbp-0x10 = -1) filled by a call through 0x14e85c0e0 is bad. The loader's own SIGSEGV handler does not report this crash (process dies with 139, no [CRASH] print). Next: identify which API fills that struct (the call at 0x14e8e6506 is right after a SysFreeString in the trace) and what it should return; check why the loader's crash handler stays silent for it.

### RE4 bring-up, session 3 — protector finished, game code reached (2026-10-25)
RE4 (re4.exe) is protected by **Enigma Protector** (the "Virus warning" window is Enigma's integrity-failure dialog; registry key `HKCU\Software\Enigma Protector\...`). With the fixes below the stub unpacks the game, resolves the game's own imports, loads its DLLs and runs game code up to a Steam check. All fixes are general loader behaviour, not RE4 hacks.
General fixes (found one by one by tracing; each unblocked the next stage):
1. **VirtualAlloc commit inside a reservation** (`platform/win32_virtual_memory.c`): MEM_COMMIT on an address inside a region the loader already reserved used to fail (always tried a fresh mmap). Now it mprotects within the reservation; a pure re-reserve of an existing range still fails like Windows. This one bug made the stub's 64 KiB reserve/commit probing fail everywhere and corrupted its decoder state.
2. **Native NT APIs** (`platform/win32_file_search.inc`): real NtProtectVirtualMemory/ZwProtectVirtualMemory, QueryDosDeviceW (C: and Z: devices), RtlDosPathNameToNtPathName_U, NtCreateFile/NtOpenFile/NtReadFile/NtWriteFile/NtClose/NtQueryInformationFile/NtSetInformationFile (Zw and Nt names; over the existing file handles), **LdrGetProcedureAddress / LdrLoadDll / LdrGetDllHandle**. The protector resolves every import itself through these, bypassing kernel32.
3. **Import binding is not a feature probe**: LdrGetProcedureAddress binds a logged failing stub (`[IMPORT] ... not implemented -> failing stub`) for any missing export of an emulated system module, and for unknown ordinals (ws2_32, oleaut32, xinput ordinal tables included) so one missing function does not abort the whole load. The `[IMPORT]` lines are the work list of functions worth implementing (currently e.g. ProcessIdToSessionId, lstrcmpiA, CreateFile2, Module32FirstW/NextW, K32GetModuleInformation, OpenEventW, GetEnvironmentVariableA, K32GetProcessMemoryInfo, Numa*, GetLargePageMinimum, WinHttp*, getaddrinfo/freeaddrinfo, GetAdaptersInfo).
4. **Fake system modules are real PE images**: kernel32/user32/ntdll/advapi32 handles are now page-aligned mapped addresses (0xFEED0000, 0xFEF10000, 0xFEF50000, 0xFEF90000, 0x40000 each) with a valid MZ/PE header and an export directory listing every implemented function (jmp stubs into the normal thunks; built lazily the first time one of those modules is requested). Protectors that read e_lfanew / walk exports themselves no longer fault.
5. **kernel32 GetProcAddress**: names that exist in the real kernel32/kernelbase export table (generated list `platform/win32_kernel32_export_names.inc`, produced by `tools/gen_export_names.py` from a Wine kernel32/kernelbase) resolve to a failing stub instead of NULL when not implemented; names that do not exist in Windows still return NULL (keeps feature probes honest).
6. **msvcrt.dll** resolves into the bundled UCRT; vsprintf/_vsnprintf/vsnprintf are bridged to `__stdio_common_vsprintf` with small guest thunks.
7. **API-set contracts** (api-ms-*/ext-ms-*) requested at run time map to the UCRT guest image (crt contracts) or kernel32 instead of mapping the tiny fixed-base stub DLLs (which collided at 0x180000000).
8. **Shared runtime directory**: guest DLL lookup now also searches `BEER_DLL_PATH` (colon separated; default `~/.local/share/beer/runtime`). It was seeded with the UCRT / VC++ runtime DLLs (api-ms-*, ucrtbase, msvcp140*, vcruntime140*, concrt140, vccorlib140) copied from RE8's `Win64/` folder, because RE4 does not ship them. The Win64 lookup now requires the file to exist (it used to "succeed" on a non-existent path).
New trace features: `BEER_API_TRACE_COUNT=<n>` (window size, default 6000, with `_FROM`), decoded strings for LdrGetProcedureAddress/LdrLoadDll/ZwCreateFile/NtOpenFile object names and Reg*Key names; TerminateProcess now dumps the guest call chain. Never trace with a filter that matches Alloc/Heap (hundreds of MB).
**Where RE4 stops now**: after the stub finishes it memory-maps an *old genuine Valve steam_api* image (strings: SteamClient014, SteamUser017, SteamUtils007, STEAMAPPTICKET_INTERFACE_VERSION001, "Loaded local steamclient64.dll"), not our emulated Steam module. It looks for `HKCU\Software\Valve\Steam\ActiveProcess`, `HKLM\Software\Valve\Steam` and steamclient64.dll, finds no running Steam, calls ShellExecuteA (steam://run/<id>) and TerminateProcess(53). Options: (a) emulate steamclient64 (CreateInterface -> ISteamClient014 with ISteamUser017/ISteamUtils007/appticket) and the ActiveProcess registry values; (b) detect guest-mapped modules that export SteamAPI_* and redirect those exports to Beer's Steam emulation; (c) find how the RUNE crack normally avoids this (steam_api64.dll on disk is the 981 KB RUNE emulator, steam_api64.rne the 295 KB original; steam_emu.ini has AppId=2050650). Not decided/implemented yet.

### RE4 bring-up, session 4 — faking a running Steam client (2026-10-25)
Decision: on Windows RE4 starts without Steam, but the old Valve client code inside the unpacked exe still checks for a running Steam, so Beer now mimics a Steam install (also useful for later work). Implemented (all general):
- **Virtual registry** (`platform/win32_registry.inc`): read-only in-memory keys/values behind RegOpenKeyA/W, RegOpenKeyExA/W, RegQueryValueExA/W, RegCloseKey (handles 0x7100+, predefined roots incl. sign-extended HKCU, Wow6432Node folded away, REG_SZ and REG_DWORD, A/W conversion). Seeded: `HKCU\Software\Valve\Steam` (SteamPath, SteamExe, Language), `...\ActiveProcess` (pid = our pid, SteamClientDll, SteamClientDll64 -> c:\program files (x86)\steam\steamclient64.dll, Universe), `HKLM\SOFTWARE\Valve\Steam` InstallPath. `BEER_FAKE_STEAM_REGISTRY=0` disables the seeding.
- **steamclient64 surface**: exports CreateInterface (-> existing interface factory, logged as `[STEAMCLIENT]`), Steam_BGetCallback, Steam_FreeLastCallback, Steam_GetAPICallResult, Steam_ReleaseThreadLocalMemory, Steam_NotifyMissingInterface. `impl_SteamClient()` is now a real ISteamClient vtable (CreateSteamPipe, ConnectToGlobalUser, GetISteamUser/Friends/Utils/Apps/UserStats/RemoteStorage/GenericInterface...), each call logged.
- OpenProcess(own pid) returns a handle and GetExitCodeProcess reports STILL_ACTIVE (Steam's IsSteamRunning check); MessageBoxA/W log `[MSGBOX] "title": text` and return a dismissed-box answer; the fake DLL handle cache grew from 32 to 128 entries (it silently ran out, which made LoadLibrary("steamclient64.dll") fail).
Result: the Steam library now reports `Loaded 'c:\program files (x86)\steam\steamclient64.dll' OK` and calls CreateInterface("SteamClient017") then "SteamClient014", but no ISteamClient method is called afterwards and the wrapper shows `Steam Error: Application load error 3:0000065432` and calls TerminateProcess(51). This is the Steam DRM wrapper's error (needs something Steam normally provides, probably the app ownership ticket / IPC result); what exactly it checks after CreateInterface is not known yet. Next: find the check (disassemble from the MessageBoxA caller, img+0xe86e36f region is only a free() helper; use BEER_API_TRACE around the last GetProcAddress calls: it fetches CreateInterface three times and then fails).

### RE4 bring-up, session 5 — Steam client integrity check passed, ticket signature is the wall (2026-10-25)
New general pieces: (1) the genuine `steamclient64.dll` from the user's Steam install (`BEER_STEAM_CLIENT_DLL` overrides; default `~/.local/share/Steam/steamclient64.dll`) is mapped as a plain data image on LoadLibrary and symlinked into the prefix at `C:\Program Files (x86)\Steam\`; the module handle/path/headers are real, all its exports resolve to Beer's own Steam emulation (the DLL is never executed). The Valve client library verifies the loaded module against the file on disk (this was `Application load error 3`) and now passes. (2) GetModuleHandleExA/W FROM_ADDRESS, GetModuleFileNameA/W per module. (3) ISteamClient vtable, ISteamUtils007 (universe 1, AppID from steam_appid/steam_emu.ini, server time, country), ISteamAppTicket (STEAMAPPTICKET_INTERFACE_VERSION001, unsigned local ticket, logged). (4) Fake system module export-table entries are now what GetProcAddress/LdrGetProcedureAddress return (32-byte `mov rax,imm64; jmp rax` slots) so inline hooks that protectors write into API entry points take effect. (5) NtQueryAttributesFile/NtQueryFullAttributesFile, Zw aliases for section calls. (6) trace decodes ZwProtectVirtualMemory regions.
Findings: the Enigma stub hooks exactly 13 ntdll file functions (ZwClose/CreateFile/OpenFile/ReadFile/WriteFile/QueryInformationFile/SetInformationFile/QueryAttributesFile/QueryFullAttributesFile/CreateSection/MapViewOfSection/UnmapViewOfSection/ProtectVirtualMemory): this is its virtual file system. Its table holds steam_api64.dll, steam_api64.rne, steam_appid.txt, steam_emu.ini etc. Our kernel32-level file/LoadLibrary calls do not go through the ntdll entry points, so the virtual files are never served.
Current stop: with the client check passed, the wrapper validates the ownership ticket (ISteamUser::GetSteamID must match the ticket, universe byte, then an RSA signature check against Valve's public key in the image, `Application load error 6:0000065432`). A Valve-signed ticket cannot be produced and patching the key/check would be modifying guest code, which the loader deliberately never does. On Windows this must not be reached (the cracked setup normally serves its own steam DLL); how that happens is not understood. Candidate explanation: the image we run is the embedded genuine steam_api64 instead of the RUNE steam_api64.dll, because the virtual-file layer (hooked ntdll file functions) is bypassed. A faithful fix would layer our kernel32 CreateFile/ReadFile/GetFileAttributes/LoadLibrary over the (possibly hooked) ntdll entry points (guest calls from host code), large work; not started.

### INCIDENT (2026-10-25): guest wrote to the user's real `~/.local/share/Steam/steamclient64.dll` — fixed in the loader, file needs repair
What happened: the loader exposed the user's Steam `steamclient64.dll` to the guest through a symlink in the prefix, and the NT file layer (`nt_open_common`, `platform/win32_file_search.inc`) mapped the access mask `SYNCHRONIZE` (0x100000) to GENERIC_WRITE. A protector's hooked ntdll file functions open files with 0x80100080, so the file was opened write-capable and later modified (same size 26,547,864, new mtime 2026-10-25 20:46, CRC32 1189772473 instead of the 1644729272 recorded in `package/steam_client_steamrt64.installed`). Only that one file changed (checked: no other file modified today in the RE4/RE8 folders or Steam root).
Fixes: (1) access mapping now treats only READ_DATA/READ_EA/EXECUTE/READ_ATTRIBUTES as read and only WRITE_DATA/APPEND_DATA/WRITE_EA/WRITE_ATTRIBUTES as write; SYNCHRONIZE alone is read. (2) the file exposed to the guest is now a read-only *copy* inside the prefix (`drive_c/Program Files (x86)/Steam/steamclient64.dll`, mode 0444), never a symlink to user files. Rule going forward: never hand the guest a path that resolves outside the prefix with write capability; prefer copies for anything user-owned.
Repair (user action): let Steam re-verify/re-extract its client package (quit Steam, delete or rename `~/.local/share/Steam/steamclient64.dll`, start Steam; or delete `package/steam_client_steamrt64.installed`). Verify with CRC32 == 1644729272.
Side effect: while the file is damaged the RE4 Steam-wrapper integrity check fails with error 3 (it passed before the corruption).

### RE4 follow-up — native DLL search ordering (2026-10-27)

Confirmed the Windows-compatible policy boundary without adding an RE4/app-ID
special case:

- `LoadLibrary` returns only modules already published as process-owned runtime
  modules before searching. Beer compatibility modules such as
  `steam_api64.dll` are no longer treated as implicitly preloaded.
- For unresolved application-private names, Beer now asks an installed guest
  native file/section hook first. If that hook declines the open,
  `steam_api64.dll` falls back to Beer's existing coherent process-wide facade
  before any host-visible same-name PE is loaded. This preserves RE8 while
  allowing a protector VFS to supply an authoritative image.
- Windows runtime DLL names (for example `winmm.dll`) stay on Beer's runtime
  surface and are not substituted by an application-private VFS. This matches
  normal Windows KnownDLL/system-directory ownership.
- Removed the host-file-exists short circuit from the native VFS path. On
  Windows, installed `NtCreateFile`/section hooks observe the loader open even
  when a same-named disk file exists; host search is the fallback after the hook
  declines it.
- Added focused policy tests for preloaded modules, runtime DLL ownership, and
  compatibility-fallback ordering.
- Added explicit `SEC_IMAGE` section identity and test coverage. Image views are
  temporarily writable while Beer applies relocations/imports, then
  `guest_dll_finish` restores PE section protections.

RE8 passed two 75-second gates after this ordering change, reaching ready BD12
and BD11 devices without loading its guest `steam_api64.dll` or a fatal loader
error (`/tmp/beer-re8-native-vfs-final.log`,
`/tmp/beer-re8-native-vfs-retention.log`).

RE4 no longer reaches the Valve ticket error during this test. Its protected
bootstrap now stops earlier at the existing nested guest-hook stack boundary
(RVA `0xe85dac4`): the hook grows below the reserved host-call stack window and
Beer rejects the resulting RSP. That is the next generic blocker before the
virtual `steam_api64.dll` open can be observed. Logs:
`/tmp/beer-re4-native-vfs-retry.log`.

### RE4 bring-up, session 6 — system-module LoadLibrary ordering fixed (2026-10-27)
Fresh reproduction stopped while a protected virtual-file hook handled
`LoadLibrary("KERNEL32.dll")`: it returned a second mapping of Beer's synthetic
kernel32 at an arbitrary address, after which the generic PE loader correctly
rejected the fixed-base, relocation-free image. This was a loader-ordering bug,
not an executable requirement. Windows returns the already loaded module before
opening a file. `prefer_emulated_module()` now applies that rule to the
process-owned kernel32/kernelbase, user32, ntdll, advapi32 and win32u modules,
so ANSI and Unicode LoadLibrary paths return the same HMODULEs as
GetModuleHandle and PEB->Ldr. No executable name, RVA, byte patch, or asset
special case was added.

Result: RE4 gets past the duplicate-kernel32 failure, completes the protected
bootstrap, loads the Steam client facade, creates SteamClient017/014, obtains
SteamUtils007/SteamUser017/STEAMAPPTICKET_INTERFACE_VERSION001, and then
deliberately exits with `Application load error 6:0000065432`. The remaining
boundary is the Valve RSA ownership-ticket signature check documented in
session 5. Beer's locally generated unsigned ticket cannot satisfy it. Producing
a Valve signature or patching/bypassing that verification is not a generic
Windows compatibility change, so it was not attempted. Validation: loader
build, `make smoke-cli`, and `git diff --check` pass. The broad `make test-input`
suite reaches an existing failure in `win32_unwind_test` at line 61 after all
earlier input/environment/shared-data/NT-section/VM/VEH tests pass; this change
does not touch unwind code.

## DEBUG TOOLS REFERENCE (consolidated 2026-10-25; all opt-in, off by default)
Standard launch (run in the background, verify with `pgrep -x loader`, stop with `pkill -x loader`; the games drive mount point changes between reboots: check `lsblk`):
`(BEER_VKD3D_SHADER_LIBRARY=<libvkd3d-shader.so path from the umu steamrt4 runtime> setsid nohup ./loader --audio=fmod "<game exe>" > <log> 2>&1 < /dev/null & disown)`
Scratchpad (tmpfs, wiped by reboot) holds logs/captures; never leave a file named dis.py there (it shadows Python's stdlib `dis`); run Python helpers with `python3 -I`.

### How to use the main workflows
- Frame capture of every render pass (colour + depth, PPM, downscaled): `BEER_BD12_CAPTURE_DIR=<dir> BEER_BD12_CAPTURE_RT=1 BEER_BD12_TRACE_FILE=<file>`, then `touch <file>` while the scene is on screen (traces and dumps the next presented frame; touch again to re-arm). Convert PPM to PNG with PIL and build a contact sheet to view. Extra switches below.
- Shader hunting: `BEER_BD12_PSO_LOG=1` ([PSO]/[PSOSHADERS] lines map pipeline hash -> VS/PS DXBC hash), `BEER_DUMP_SHADERS=<dir>` (writes <hash>.dxbc / .spv), disassemble with `spirv-dis` (found under the Android NDK shader-tools directory) and read; compute shaders of a traced frame are listed as `[TRACE] dispatch cs=<hash> groups=...`; capture a shader's buffers with BEER_BD12_CAPTURE_CS.
- Guest code reverse engineering: BEER_EXIT_DUMP* / BEER_HOOK_LOG / BEER_PATCH_BYTES / BEER_API_TRACE / BEER_PEEK_OBJ + BEER_WATCH_*, disassemble dumps with `objdump -D -b binary -mi386:x86-64 -M intel --adjust-vma=<base> file`.
- Crash location when the loader's own handler is silent: `gdb -batch -ex "handle SIGSEGV stop nopass" -ex run -ex "info registers" -ex "x/24gx \$rsp" -ex "x/8i \$rip-16" --args ./loader ...` (running under gdb works; only `gdb -p` attach and perf are blocked).

### Graphics / BD12 (D3D12 on Vulkan)
- BEER_BD12_FPS=1 frame rate line each second; BEER_BD12_PROF / BEER_BD12_SAMPLE / BEER_PROF_SAMPLE profiling; BEER_BD12_TS_LOG GPU timestamp log; BEER_BD12_RES_LOG, BEER_BD12_HEAP_LOG, BEER_BD12_VIEW_LOG (buffer view cache), BEER_BD12_CLEAR_LOG (UAV clears), BEER_BD12_BIND_LOG (bound buffer VAs per draw/dispatch in traced frames), BEER_BD12_INDIRECT_LOG, BEER_BD12_FLIGHT_RECORDER.
- Trace and capture: BEER_BD12_TRACE=1, BEER_BD12_TRACE_FILE=<file> (touch to trace next present), BEER_BD12_CAPTURE_DIR (output dir for all captures), BEER_BD12_CAPTURE_CS=<hash prefixes> (dump a compute shader's CBV/SRV before and UAV buffers/images after each dispatch), BEER_BD12_CAPTURE_DRAWS=1 (indirect draw counts/args), BEER_BD12_CAPTURE_TWICE, BEER_BD12_CAPTURE_3D=1 (every dispatch that writes a 3D image), BEER_BD12_CAPTURE_RT=1 (every render pass's colour and depth targets as PPM; BEER_BD12_CAPTURE_RT_SCALE=<n> downscale, default 4; BEER_BD12_CAPTURE_RT_DEPTH_ONLY=1 skip colour; BEER_BD12_CAPTURE_DEPTH_MAXPIX=<n> largest depth map to save), BEER_BD12_CAPTURE_SRV_DEPTH=1 (depth textures sampled by traced compute dispatches), BEER_BD12_COPY_LOG=1 ([COPYIMG] image copies and [CLEARDSV] depth clears in traced frames), [SHADOWPASS] lines list depth passes (clear flag, draw count). BEER_BD12_RB_LOG / BEER_BD12_RB_DUMP=all (GPU->CPU readbacks and their contents), BEER_BD12_DUMP_SPIRV, BEER_D3D11_CAPTURE_DIR, BEER_FRAME_DUMP_DIR / _INTERVAL / _LIMIT, BEER_FRAME_CAPTURE_PATH / _MIN_PRESENT.
- Behaviour switches used as experiments: BEER_BD12_PROXY_ALWAYS=0 (restore real occlusion-proxy depth test), BEER_BD12_PROXY_BIAS=<n>, BEER_BD12_FORCE_INST=1|2, BEER_BD12_INDIRECT_FORCE, BEER_BD12_SYNC_ALL, BEER_BD12_SYNC_SUBMIT, BEER_BD12_NO_IMAGE_ZERO, BEER_BD12_ASYNC_PSO, BEER_SPV_FLOAT_CONTROLS=0, BEER_SPV_SYNC, BEER_NO_RT=1 (disable Vulkan ray tracing), BEER_DXR_PROBE=1 + BEER_DXR_PROBE_SM=<hex>, BEER_DXIL_SPIRV_LIBRARY, BEER_DXIL_VERBOSE.
- Presenter / Vulkan: BEER_PRESENT_MODE, BEER_PRESENT_TIMING, BEER_PRESENT_SKIP_ALL / _SKIP_FLIP, BEER_PRESENTER_CPU_X11 / _CPU_STAGING, BEER_VULKAN_PERF(+_MIN_US), BEER_VULKAN_GPU_KEEPALIVE, BEER_VULKAN_DEVICE_LOSS_DIR, BEER_VK_CHECKPOINTS, BEER_VK_DEBUG_UTILS (driver messages, incl. Mesa device-loss reasons), BEER_VULKAN_DRAW_PROVENANCE, BEER_VULKAN_GUI_DRAW_TRACE, BEER_VULKAN_CACHE_TRACE, BEER_VULKAN_COMPOSITOR_SPV / _INDEXED_SPV, BEER_RENDER_DIAGNOSTICS, BEER_D3D11_DIAGNOSTICS, BEER_D3D12_DIAGNOSTICS, BEER_D3D12_STARTUP_TIMING, BEER_DXGI_VRAM_MB / _SHARED_MB, BEER_PHYS_MB.

### Input / window / messages
BEER_INPUT_DIAGNOSTICS=1 (X11 buttons/keys, raw input, DirectInput state, SetCapture, GetSystemMetrics first queries, DI stub calls), BEER_MESSAGE_DIAGNOSTICS=1 (message queue/take), BEER_RE8_ACTION_TRACE=1 (signature-guarded RE8 raw-edge/action resolver/predicate tracing), BEER_RE8_CURSOR_GATE_BYPASS=1 (signature-guarded RE8 diagnostic workaround; verified to restore aim/fire by accepting the cursor-in-active-viewport predicate), BEER_DI_NO_ENUM=1 (old DirectInput EnumObjects behaviour), BEER_NO_XI2=1, BEER_HOST_CURSOR, BEER_UI_CONTROL_TRACE, BEER_UI_STATE_TRACE, BEER_MAIN_THREAD_DIAGNOSTICS, BEER_EVENT_DIAGNOSTICS, BEER_SYNC_DIAGNOSTICS, BEER_WAIT_DIAGNOSTICS, BEER_SLEEP_DIAGNOSTICS, BEER_THREAD_DIAGNOSTICS.

### Guest-code introspection (diagnostic code patching; uses trampolines, never on by default)
- BEER_API_TRACE=1 (+BEER_API_TRACE_FROM=<n> skip the first n calls, 6000 calls logged): every guest->host API call with name and first four args, strings decoded for GetModuleHandle/LoadLibrary/GetProcAddress/GetFileVersion.
- BEER_HOOK_LOG="hexaddr:displaced_bytes;..." (+BEER_HOOK_LAZY=1 to install on the first HeapAlloc, needed when a packed stub unpacks its code at run time): logs rcx/rdx/r8 and the return address at a guest function entry; displaced bytes must be an instruction boundary >= 14 with no rip-relative instructions.
- BEER_PATCH_BYTES="hexaddr:hexbytes;..." patch guest code before it runs (also overwritten by self-unpacking stubs); BEER_SLOT_NAMES=<hex slots> names the import behind an IAT slot.
- BEER_EXIT_DUMP=<dir> on ExitProcess: dumps code around the callers (exit_code_N.bin); BEER_EXIT_DUMP_SPAN=<bytes before return> larger window; BEER_EXIT_DUMP_ADDR=hexaddr,hexlen dumps guest memory to exit_mem.bin; BEER_EXIT_STACK=1 lists image return addresses on the guest stack; BEER_EXIT_STACK_PTRS=1 dereferences pointer-looking stack words.
- BEER_VM_LOG=1 logs VirtualAlloc and HeapAlloc (first 300); BEER_HEAP_GUARDS=1 guard-page heap; BEER_HEAP_ZERO=1 / BEER_HEAP_ALIGN=1 experiments; BEER_ENABLE_KNOWN_TARGET_PATCHES / BEER_ENABLE_HARD_PATCHES / BEER_ENABLE_TRANSACTION_PATCHES opt in to old game-specific patches.

### Other subsystems
BEER_STEAM_DIAGNOSTICS=1 (ISteamApps calls), BEER_FILE_DIAGNOSTICS, BEER_SAVE_DIAGNOSTICS, BEER_NT_SECTION_DIAGNOSTICS, BEER_EXCEPTION_DIAGNOSTICS, BEER_COM_DIAGNOSTICS, BEER_DEBUG_CRASH, BEER_CRASH_RECOVERY_LIMIT, BEER_EXECUTABLE_TLS(+_TIMEOUT_MS), BEER_WASAPI_DIAGNOSTICS / _PACKET_DIAGNOSTICS, BEER_MF_DIAGNOSTICS / _MF_AUDIO_DUMP / _MF_PROBE_STREAM, BEER_SEKIRO_AUDIO_UNMUTE, BEER_PREFIX, BEER_ALIGN_OLD.
- BEER_BD11_STATS=1 (BD11 per-120-frame counters), BEER_BD11_TRACE, BEER_D3D11_LEGACY=1 (old D3D11 path)
- BEER_D3D11_CALL_STATS=<file> (counts D3D11 device/context vtable calls, rewritten every 5 s; see Sekiro section)
- BEER_API_TRACE_COUNT=<n> (trace window size), BEER_DLL_PATH=<dir[:dir]> (extra guest DLL search path, default ~/.local/share/beer/runtime), BEER_API_TRACE_FILTER / BEER_API_TRACE_NEARBY (see session 2). `tools/gen_export_names.py <C array name> <dll...>` regenerates export-name lists from PE files.
(The list above matches every BEER_* variable currently read by the sources; ones marked with a short note are the ones documented in detail elsewhere in this file.)

### BD11 status (2026-10-25, end of session)
BD11 is now OPT-IN (`BEER_D3D11_BD11=1`); the legacy D3D11 path is the default again. Findings: the 16-bit index format (DXGI 57 = R16_UINT, 32-bit is 42) was misread and is fixed; with it the Sekiro title composited mostly right but with ghosted/overlapping layers and vertical streaks; later builds rendered black and stuttered the whole PC (cause unknown, readbacks of RT0 were all zero). Splash screens (frames ~107-323) show only black fade polygons; they are probably Bink movies (needs compute Dispatch, not implemented in BD11). New debug env vars: BEER_BD11_FRAMELOG (per-frame draw counts), BEER_BD11_HOSTBUF (host-visible buffers so traces can read them), BEER_BD11_SYNC_DRAWS (flush+wait after each draw; hangs/slow), BEER_BD11_SPLIT_DRAWS, BEER_BD11_DUMP_SHADERS=<dir>, BEER_BD11_DUMP_PRESENT/DUMP_DIR and BEER_BD11_DUMP_DRAWS (readback dumps; unreliable, all-zero output), BEER_BD12_CAPTURE_DEBUG. BD12 RT capture produced no files on BD11 in this session (end_rendering never ran while the trace window was active).

### PRAGMATA native bring-up (2026-10-27)
`/mnt/FE5007855007443D/Games/PRAGMATA/PRAGMATA.exe` is a 64-bit RE Engine/D3D12 image with four mandatory process-attach TLS callbacks and transformed code sections. The implementation boundary is strict: Beer must not load Wine/Proton/Windows compatibility DLLs, copy foreign export inventories, hardcode title RVAs/branches, or bypass guest faults. The shader translator is the only permitted third-party loader component. `docs/pragmata-compatibility-requirements.md` and the standard-library-only `tools/pe_requirements.py` record the reproducible PE contract.

Generic loader work completed during bring-up:
- Executable TLS runs unconditionally. A callback fault or watchdog timeout now fails startup closed; callback 3 and entry are never run with partial TLS state. The old NULL-call-success recovery and manager opt-in were removed.
- Corrected documented x64 `KUSER_SHARED_DATA` offsets (`CyclesPerYield=0x2e6`, `LastSystemRITEventTickCount=0x2f4`, `NumberOfPhysicalPages=0x2f8`, `SharedDataFlags=0x300`, `QpcFrequency=0x310`) with focused assertions.
- Beer-owned system modules are published in `PEB->Ldr`. Their virtual files support `CreateFileW -> CreateFileMappingW -> MapViewOfFile -> CloseHandle -> UnmapViewOfFile`; callback 1 now maps and parses native synthetic `ntdll.dll` and `win32u.dll` without external files.
- Removed dispatch entries where old zero stubs shadowed real file-mapping APIs, `WriteFile`, and `GetSystemMetrics`; the current 1,060-name dispatch table has unique names.
- Synthetic module exports are now module-owned, derived from the guest's module-qualified imports plus Beer's implemented `Nt*`/`Zw*`/`Rtl*`/`Ldr*` aliases. Current catalogs: kernel32 272, user32 109, ntdll 50, advapi32 15, win32u 0. Calls still enter through Beer dispatcher thunks rather than jumping from a guest stack into host C.
- Corrected malformed synthetic PE layout. Headers occupy `0x0000..0x0fff`, aligned read-only `.edata` begins at RVA `0x1000`, executable `.text` is separate, and raw offsets equal RVAs for Beer-owned file mappings. The old `.edata` at RVA `0x400` overlapped headers and violated `SectionAlignment=0x1000`.

Current runtime state: callbacks 0 and 1 return consistently. Callback 2 remains nondeterministic (natural return, internal fault, or watchdog overrun), but successful runs complete callbacks 2 and 3 and reach entry. The PE `IMAGE_TLS_DIRECTORY64.AddressOfIndex` field is now represented as a 64-bit VA whose target is explicitly written as a 32-bit `DWORD`; it was previously declared as `u64 *`, causing an incorrect eight-byte store that overwrote the adjacent four bytes. A focused PRAGMATA run after this ABI correction still completed callbacks 0/1 and remained in callback 2 until the 30-second diagnostic watchdog, so this real corruption bug was not the sole callback-2 blocker. RE8 was run immediately after the change as the mandatory regression gate; its startup behavior was unchanged from the current working baseline. Logs: `/tmp/beer-prag-tls-index-dword.log` and `/tmp/beer-re8-after-tls-index-fix.log`. The first stable post-TLS fault is now at image RVA `0xef75090`, dereferencing `0x2fcc74f80`. Registers show `R11=R15=fault`, and stack values include Beer kernel32 base/export metadata. Crucially, `0x2fcc74f80 == 3 * 0xfeed0000 + 0x4f80`; moving the synthetic export layout moved this derived address by the same amount. This localizes the remaining contract to how transformed guest code consumes Beer-owned module/export metadata, not graphics or guessed win32u exports. Do not invent a win32u catalog without an observed lookup.

Follow-up tracing decoded the exact failure. RVA `0xef75090` is `mov r9w,[r15]`. Its state record at `RSI` contains kernel32 export pointers: `[RSI+0x48]=[RSI+0x58]=0xfeed1a80` before the transformed arithmetic. The faulting block combines those equal pointers with `R15=0x101122500` and carry set, writes `0x1fdda3500` back to `[RSI+0x48]`, then adds the original `0xfeed1a80`, producing the fault `0x2fcc74f80`. A debugger watch at the producer confirmed these values directly. This is not an absent allocation; it is a bad arithmetic/control-flow path over otherwise valid export metadata. The next investigation must identify the branch/exception state that selects this block, without patching it. Also corrected `IMAGE_DIRECTORY_ENTRY_EXPORT.Size` to span the complete generated metadata (tables plus strings), while keeping executable thunks outside that range; the previous fixed size `0x28` described only the directory header. This standards fix did not change the failing path.

2026-10-27 forwarder correction: the stable resolver state was positioned on `kernel32.dll!RtlLookupFunctionEntry`. Beer had two incomplete representations for native names imported through Kernel32: first a duplicate executable stub in Kernel32, then removal from Kernel32 entirely. Synthetic Kernel32 now retains its declared public names but encodes `Nt*`/`Zw*`/`Rtl*`/`Ldr*` entries as standard PE forwarder strings (`ntdll.<name>`); `GetProcAddress` follows these recursively to Beer's ntdll dispatcher stub. The executable stub remains solely in ntdll. RE8 passed the mandatory 75-second gate and reached a ready BD12 device without loading guest `steam_api64.dll` (`/tmp/beer-re8-after-pe-forwarders.log`). Four PRAGMATA samples still produced the existing split (one TLS completion followed by `0x2fcc74f80`, one transformed callback-2 fault, and two overruns), so correct forwarder semantics did not resolve the transformed state defect. Logs: `/tmp/beer-prag-pe-forwarders-{1..4}.log`. A subsequent diagnostic-only in-process validator was reverted after a single RE8 run encountered its pre-existing nondeterministic startup recovery fault; the final forwarder-only build then passed a fresh 75-second RE8 gate (`/tmp/beer-re8-forwarders-final.log`).

2026-10-27 continuation after the forwarder gate: a fresh native run completed all four TLS callbacks and reproduced the unchanged post-TLS fault at `0xef75090` (`/tmp/beer-prag-provenance-1.log`). A debugger capture at callback 2 entry established that the architectural floating-point state is already the normal Windows process state (`MXCSR=0x1f80`, x87 control word `0x037f`, `DF=0`) and the callback receives `RCX=image base`, `RDX=DLL_PROCESS_ATTACH`, `R8=NULL`; missing x87/SIMD initialization is therefore not the source. The `0x4d454e4600000000` value is deliberately synthesized from four embedded `FNEM` constants in the image, not read from uninitialized loader memory. The two bad transfer consumers remain transformed dispatch sites, so handling the marker as an exception or patching the targets would be title-specific and incorrect. An isolated outer TLS-runner stack-alignment retest (`0x20 -> 0x28`) passed the mandatory RE8 75-second BD12 gate (`/tmp/beer-re8-after-tls-boundary.log`) but made PRAGMATA worse: three of four 35-second samples did not finish callback 2 and the only completion reached the same `0xef75090` fault (`/tmp/beer-prag-tls-boundary-{1..4}.log`). It was reverted. No runtime behavior was retained from this increment.

2026-10-27 load-config continuation: Beer did not process the PE32+ load configuration before TLS. PRAGMATA's `SecurityCookie` VA points into its mapped image and still held the standard AMD64 linker sentinel `0x2b992ddfa232`. Beer now initializes only that documented field, before section protections and TLS, using host entropy masked to the MSVC x64 48-bit cookie domain; existing non-default image cookies are preserved. The first run completed every TLS callback naturally but still reached the unchanged post-TLS fault `0x2fcc74f80`, while three follow-up samples produced two callback-2 overruns and one known `FNEM` transformed transfer. This is therefore a retained generic loader correction, not the remaining root cause. RE8 passed its mandatory 75-second gate, reaching ready BD12 and BD11 devices without a fatal loader error or guest Steam DLL regression. Focused shared-data and NT-section tests pass. Logs: `/tmp/beer-prag-security-cookie-{1..4}.log`, `/tmp/beer-re8-after-security-cookie.log`.

2026-10-27 resolver-provenance continuation: a fresh unmodified run completed all four TLS callbacks and reproduced `RVA 0xef75090` (`/tmp/beer-prag-current.log`). Debugger breakpoints at the transformed block established its exact incoming state (`/tmp/prag-statefull.log`, `/tmp/prag-edges.log`). `R10=0xfeed1970` points to Kernel32's `AddressOfNames[204]`, `R13=0x110` is the exact 272-name export count, and that name is `RtlLookupFunctionEntry`; indices 203 and 205 are `RtlCaptureStackBackTrace` and `RtlPcToFileHeader`. On entry, `[RSI+0x48]=[RSI+0x58]=0xfeed1a80`, the valid `AddressOfNameOrdinals` base. The transformed block itself first changes the slot to `0x1fdda3500`, then to `0x2fcc74f80`, and only afterward dereferences it. Thus the synthetic table is still valid at the incoming edge; the corruption is selected by an indirect transformed control-flow edge, not by an out-of-bounds table cursor or malformed forwarder string. A small generic experiment synchronized `GetLastError`/`SetLastError` with `TEB+0x68`; it produced the identical fault and was fully reverted. No runtime behavior was retained, so no RE8 gate was required for that diagnostic increment.

2026-10-27 continuation: native exception diagnostics show the transformed callback-2 failures are deliberate computed transfers, not ordinary C frames. Examples: RVA `0xd1bb559` executes a `ret` after exchanging its continuation into `[rsp+8]`; the current top word is the non-address value `0x4d454e4600000000`. RVA `0xe10a0ad` executes `jmp r11` with `r11=0x4d454e4600000000`. Neither RVA has a static `.pdata` entry, so first-pass SEH correctly reports zero frames for the former and only the surrounding leaf for the latter; inventing an unwind is not valid. The shared marker means an earlier transformed branch or decode state selected a data value as its next block.

A generic ASLR experiment moved all Beer synthetic modules from their low fixed addresses to host-selected high mappings. On the run that completed TLS, the same RVA `0xef75090` then dereferenced NULL instead of `3*kernel32_base+offset`. This proves the bad arithmetic truncates or otherwise assumes a 32-bit module-base representation; it does not prove that high host mappings are the correct fix. A later controlled rerun, after restoring Beer's Steam facade policy, showed RE8 remained healthy for the 75-second gate with dynamic system-module mappings. PRAGMATA nevertheless regressed: four samples produced two callback-2 watchdog overruns and two transformed bad-continuation faults, with no successful TLS completion. The experiment was therefore reverted for PRAGMATA correctness, not RE8 compatibility. Keep the stable low mappings until the callback-2 state producer is understood. Logs: `/tmp/beer-prag-dynamic-modules.log`, `/tmp/beer-prag-dynamic-{1..4}.log`, `/tmp/beer-re8-dynamic-modules.log`.

2026-10-27 gated continuation: audited the outer handoff into `executable_tls_process_attach`. An isolated `0x20 -> 0x28` stack-reservation experiment tested whether the helper entered with the wrong Windows x64 alignment. RE8 passed the mandatory 60-second D3D12 gate (`/tmp/beer-re8-after-tls-align.log`). Four PRAGMATA samples improved the TLS-completion count from one of three low-base baseline runs to two of four, but callback 2 still produced watchdog overruns and the successful runs reached the unchanged post-TLS fault `0x2fcc74f80`. Because this did not remove either failure mode and inline-C stack assumptions remain involved, the experiment was reverted rather than retained. Logs: `/tmp/beer-prag-tls-align-{1..4}.log`.

Diagnostic breakpoints were then placed immediately before the two known consumers of `0x4d454e4600000000` (RVAs `0xd1bb537` and `0xe10a0a2`) without changing guest memory or control flow. Three debugger runs did not hit either producer-side condition: one remained in callback 2 until the external timeout, while two completed all TLS callbacks and reached `0xef75090`. This narrows the marker path to a less frequent transformed branch and confirms that ordinary successful TLS runs do not pass through those exact consumers with the marker already loaded. The next safe step is a write watch/provenance trace on the callback-2 stack slot or register source, armed only after callback 2 entry; do not add another module-layout or guessed-export change. Logs: `/tmp/prag-marker-gdb-{1..3}.log`.

2026-10-27 exact post-TLS write provenance: bounded instruction stepping and breakpoints across the 85-instruction resolver block corrected the earlier interpretation of the `0xef75090` fault. On entry at `0xef74fd0`, `[RSI+0x48]=[RSI+0x58]=0xfeed1a80` is still the valid Kernel32 `AddressOfNameOrdinals` pointer. The first store at `0xef7502f` writes `0x1fdda3500`. The taken opaque branch at `0xd944d59` then computes `R11=0x2fcc74f80`; when control returns at `0xef75060`, `R13` has been made equal to the state-record base, and the disguised store at `0xef75067` (`[R13+0x30f4c679]` after subtracting `0x30f4c631`) overwrites `[RSI+0x48]` with that final bad pointer. At `0xef75083`, `R15=0`, so `0xef75089` does not add another base: `0xef75090` simply dereferences the already-corrupted slot. The corrupting control-flow decision is therefore at or before the `0xd944d59` path, not at the final read. Logs: `/tmp/prag-step-edge-3.log`, `/tmp/prag-write-trace-2.log`.

2026-10-27 resolver-state producer continuation: hardware watchpoints were armed at entry before the resolver initialized its VM record. `[state+0x58]` first becomes `0xfeed1a80` at RVA `0x1100a2a1`; `[state+0x48]` becomes the same value at RVA `0x13842451`. At the latter write, the live state is coherent: `R12=kernel32 base`, `R10=AddressOfNames[204]`, `R13=272`, `R11=AddressOfNameOrdinals`, and the old slot contains the ordinal-table RVA `0x1a80`. The transformation therefore performs the expected RVA-to-VA conversion exactly once before the later corrupting block. Reading the selected export directly confirms name index 204, ordinal 204, and function RVA `0x2b21`, which lies inside the export directory and contains the valid forwarder string `ntdll.RtlLookupFunctionEntry`. Thus the producer is not supplying a malformed pointer, ordinal, function RVA, or forwarder. The constant-only opaque predicate at `0xef7503e..0xef7505a` deterministically falls through the first branch and takes `JA` to `0xd944d59`; the remaining target is the earlier transformed decision that routes a valid lookup into this block, not any final pointer arithmetic. No loader behavior was changed. Logs: `/tmp/prag-slot-early.log`, `/tmp/prag-loop-context.log`, `/tmp/prag-lookup-state.log`, `/tmp/prag-compare.log`.

2026-10-27 full resolver-iteration continuation: a corrected thread-safe hardware watchpoint on the resolver candidate slot captured the complete Kernel32 pass (`/tmp/prag-candidate-provenance.log`). The transformed code visits all 272 sorted export-name strings in order, from `AcquireSRWLockExclusive` through `lstrcmpiA`; this is a linear enumeration, not a binary lookup stopped on `RtlLookupFunctionEntry`. Each iteration advances the name-RVA cursor by four bytes (`0xfeed1640..0xfeed1a7c`) while retaining the valid ordinal-table VA. After the final name, RVA `0xd5c6508` clears the candidate and name-table state and sets the loop count to the exact export count (`0x110`); only then does control enter `0xef74fd0`. Consequently, the earlier claim that `RtlLookupFunctionEntry` was the selected/matched export was too strong: index 204 was merely the cursor position seen in one intermediate snapshot. The stable failure is an end-of-enumeration/finalization path after the complete synthetic Kernel32 namespace has been scanned. The next target is the accumulated resolver result/signature (state slot `+0x28`, final value `0x28ba420b`) and the expected module identity/export-surface invariant, not the ordinal/function/forwarder tuple at index 204. No loader behavior changed and RE8 was not exposed to a runtime edit. Additional state captures: `/tmp/prag-resolver-exhausted.log`, `/tmp/prag-resolver-request.log`.

Two nearby hypotheses were falsified. `BEER_EXCEPTION_DIAGNOSTICS=1` reports zero frame handlers and an ordinary unhandled access violation only at the final read; an apparent earlier `ret` in wrapped objdump output was actually the last byte of a displacement, so this is not missing exception-driven continuation. Expanding the allocated `PEB_LDR_DATA`/`LDR_DATA_TABLE_ENTRY` tails to zeroed modern sizes produced the same callback-2 overrun/marker split and the identical `0x2fcc74f80` post-TLS fault in four samples; that probe was reverted. Logs: `/tmp/beer-prag-exception-path-{2,3}.log`, `/tmp/beer-prag-ldr-layout-{1..4}.log`.

Validation at this checkpoint: loader builds; CLI smoke, NT section-object, and shared-data tests pass; diagnostics and `git diff --check` pass. The complete `make test-input` suite still reaches the pre-existing `win32_unwind_test.c:61` assertion after all preceding tests pass. Representative traces: `/tmp/beer-prag-aligned-pe-2.log`, `/tmp/beer-prag-aligned-repeat-{1..4}.log`, `/tmp/beer-prag-export-size.log`, `/tmp/prag-state-gdb.log`, and `/tmp/beer-prag-seh-{1..3}.log`.

2026-10-28 kernel32 registry exports (retained): the `0xef75090` fault was a failed export-table lookup. The guest walks
the complete synthetic kernel32 export table and, on Windows, expects to find the core registry API there (since
Windows 7, kernel32 re-exports `api-ms-win-core-registry-l1`: `RegOpenKeyExA/W`, `RegQueryValueExA/W`, `RegCloseKey`,
...). Beer only published names the executable imports, so the lookup ran off the end of the table and later code
dereferenced a garbage ordinal-table pointer (`3 * AddressOfNameOrdinals`, the signature seen in every run). Fix in
`fake_pe_exports_build`: Beer's implemented `Reg*` routines (excluding `Register*`) are now exported from both
kernel32 and advapi32. Generic Windows behavior, Beer-owned implementations only, no executable-specific data.
Result under gdb: all four TLS callbacks complete and the lookup succeeds (kernel32 285 exports, advapi32 23).
Outside gdb, callback 2 still sometimes stalls (unchanged, pre-existing nondeterminism).

New stop point: after the entry point, RIP RVA `0xf022e48`, fault `0x2fcc750b8` = `3 * 0xfeed1ae8` (the new kernel32
ordinal-table VA), i.e. the same "export not found" signature for a second lookup. The lookups are done by the title's
protection layer. Per project policy we do not reverse-engineer DRM/anti-tamper internals, so this was not traced
further. The second missing export has not been identified. Next steps that stay within policy: compare Beer's
synthetic module surfaces against documented Windows module ownership (for example, other API sets that kernel32
re-exports) and add Beer-implemented routines where Windows documents them, rather than tracing the guest code.

Experiments run and reverted (not retained): exporting every Beer-implemented name from kernel32 (1088 names) and
a temporary env-gated hook that loaded ~900 kernel32 names from a scratch file. Neither left code in the tree.
RE8 regression gate completed: the registry-export build reached ready BD12 and BD11 devices and remained active for the full 75-second bounded run (`/tmp/beer-re8-after-prag-registry.log`), with no guest `steam_api64.dll` load or fatal runtime line. A later experiment that added four more registry routines and two unrelated Kernel32 names hit RE8's known nondeterministic worker recovery after BD12 initialization; that entire experiment was reverted, rebuilt, and is not retained.

2026-10-28 follow-up validation: a fresh non-debugger PRAGMATA run completed all four TLS callbacks with the retained 285-export Kernel32 surface, proving the first registry-export correction is active outside gdb. Entry now consistently reaches the second failed-lookup signature at RVA `0xf022e48`, fault `0x2fcc750b8` (`/tmp/beer-prag-after-registry-current.log`). Static inspection of PRAGMATA's own import metadata and embedded documented API strings found several plausible dynamic names, but adding names speculatively is not acceptable: a two-name test did not produce a successful sample, and a broader four-registry-function test tripped the RE8 gate, so both were reverted. The next safe step is to stabilize the Kernel32 contract from a Beer-owned, documented manifest with structural unit coverage, then retest the second lookup one API family at a time rather than deriving a title-specific name from protected code.

2026-10-28 Wine-oracle Local memory contract (retained): a filtered external Wine relay showed the successful PRAGMATA path calling `LocalAlloc` 1,743 times, `LocalFree` 1,635 times, and `LocalReAlloc` 352 times. Beer implemented only the first two, directly through untracked host `malloc`, while its stable synthetic Kernel32 identity omitted the coherent Local-memory family. Added first-party fixed-handle semantics for `LocalAlloc`, `LocalFree`, `LocalReAlloc`, `LocalSize`, `LocalLock`, and `LocalUnlock`, backed by Beer's tracked process heap; movable handles are rejected rather than falsely represented as pointers. Added the six implemented names to the Beer-owned Kernel32 contract and its structural test. No Wine code, export inventory, binary, address, or implementation was copied—the relay was used only to prioritize documented behavior. PRAGMATA's synthetic Kernel32 grew from 297 to 301 names (two names were already imported). A successful-TLS sample still reached the second exhausted lookup at RVA `0xf022e48`; its derived fault moved with the ordinal table to `0x2fcc75238`, so Local memory is not that specific missing contract. Two further samples took the known callback-2 sentinel path. RE8 passed the mandatory 75-second gate: BD12 and BD11 initialized, 2560x1440 swapchains presented, no guest Steam DLL/fatal/device loss, and the process ended only by external timeout. Logs: `/tmp/beer-prag-local-memory-{2..4}.log`, `/tmp/beer-re8-after-local-memory.log`.

2026-10-28 native API-set namespace (retained): Beer previously left `PEB->ApiSetMap` at the documented x64 offset `0x68` NULL and handled API-set names only inside its own `LoadLibrary`/import code. That diverges from Windows 10 for code which reads the PEB directly. Added a first-party version-6 API-set namespace builder (`platform/win32_apiset.c/.h`) and structural unit test. `setup_teb_peb` now publishes a validated process-lifetime map before executable TLS; it contains only core contracts backed by Beer's own Kernel32/NTDLL implementation surface. No foreign DLL, copied namespace, executable name, app ID, or title RVA is used. PRAGMATA still completes all four TLS callbacks in successful samples and reaches the unchanged second lookup at `0xf022e48`, so the NULL namespace was a real ABI omission but not this lookup's root cause. RE8 passed the mandatory 75-second gate after the change, reaching ready BD12 and BD11 devices with no fatal line or guest Steam DLL (`/tmp/beer-re8-after-apiset.log`). Focused environment, API-set, shared-data, and NT-section tests pass.

The same audit found two existing truthful registry implementations, `RegOpenKeyA/W`, which were accidentally absent from `g_impls` and therefore from both documented registry export surfaces. They are now registered; this preserves the existing 285-name PRAGMATA Kernel32 surface because those names were already imported, but makes dynamic dispatch consistent. Three PRAGMATA samples retained the established callback-2 nondeterminism and unchanged second lookup; RE8 again passed the 75-second BD12/BD11 gate (`/tmp/beer-re8-after-regopen.log`). Logs: `/tmp/beer-prag-apiset.log`, `/tmp/beer-prag-regopen-{1..3}.log`.

### Ghost of Tsushima Director's Cut first bring-up (2026-10-25)
`/mnt/56A4064AA4062CD5/Games/Ghost of Tsushima DC/GhostOfTsushima.exe` (clean PE sections, no heavy protector; D3D12, Streamline `sl.interposer.dll`, DirectStorage, EOS/Steam). General loader fixes made while getting it going (all in the generic API surface):
- `platform/win32_bcrypt.c`: real CNG (BCryptOpenAlgorithmProvider/GetProperty/CreateHash/HashData/FinishHash/DuplicateHash/DestroyHash/Hash/GenRandom, MD5/SHA1/SHA256/384/512 + HMAC) over libcrypto (`-lcrypto` added to LDFLAGS). Missing `BCryptGenRandom` made the game ExitProcess(1) at once.
- `platform/win32_version.c`: version.dll (GetFileVersionInfoSize/GetFileVersionInfo/VerQueryValue A+W) reading the RT_VERSION resource of PE files. NOTE: `platform/win32_missing_exports_table.inc` is searched BEFORE the main `g_impls` table (first match wins), so a generated stub there shadows a real implementation; I removed the stubs for the names implemented here (GetFileVersionInfo*, VerQueryValue*, inet_ntop, gethostname, GetVersionExA).
- Winsock `inet_ntop`, `gethostname` (ordinal 57), `SHCreateDirectoryExW` (real mkdir -p), `SetFilePointerEx` (was a stub returning FALSE), `GetVersionExW/A` (Windows 10 build 19045), `EnumDisplayDevicesW/A` (adapter + monitor from the host GPU info).
Where it stops now: reaches `D3D12CreateDevice`/BD12 (device ready) then the game's own checks fail: "No installed graphics card detected" (probably nvapi missing: `nvapi_QueryInterface` -> NULL, plus sl.interposer `D3D12SerializeRootSignature` stub returning NULL), "Shader Model 6.6 support not detected" (BD12 reports SM 0 unless `BEER_DXR_PROBE=1 BEER_DXR_PROBE_SM=66`), and with SM 6.6 "GPU is not supported" because `CheckFeatureSupport(D3D12_OPTIONS)` is all zeros (ResourceBindingTier etc.). Real support needs the DXIL (SM6.x) path for all stages plus a bindless descriptor model in BD12 (same prerequisite as RE8 ray tracing, see the DXR section above). Logs: scratchpad got*.log.

### Manager app + live control channel (2026-10-25)
- `manager/beer_manager.py` (Python, GTK4 + libadwaita, `manager/install.sh` adds the `beer-manager` command and an app-grid entry). Library in `~/.config/beer/library.json` (nothing preloaded, add via +), loader/vkd3d paths in `~/.config/beer/manager.json` (auto-detected), logs in `~/.local/state/beer/logs/` (last 30 kept). Launch builds the command (`--audio=...`, extra args/env, `BEER_VKD3D_SHADER_LIBRARY`, `BEER_TIME_SCALE`). Running page auto-discovers every loader socket (also games started from a terminal): fps, CPU, RSS, threads, uptime, game-speed slider + quick stops, pause, log viewer/copy, stop (SIGTERM to that pid only).
- Loader side: `platform/beer_control.c` = unix socket `$XDG_RUNTIME_DIR/beer/<pid>.sock` (dir 0700, socket 0600, `/tmp/beer-<uid>/` fallback), one JSON object per line: `hello`, `status`, `settings`, `set {name,value}`; settings registry (name/label/type/min/max/default/live) so the UI can be generated; floats are fixed point (milli) because the loader is built without SSE. Settings today: `time_scale` (0.05..10) and `paused`.
- Time multiplier: `platform/beer_time.c` (virtual monotonic/realtime clocks, continuous across changes, raw clock fast path until first used). Applied to QueryPerformanceCounter, GetTickCount/64, timeGetTime, GetSystemTimeAsFileTime/Precise and the KUSER_SHARED_DATA clock updater. NOT scaled: GetLocalTime/GetSystemTime, rdtsc, Sleep durations, audio pitch. `BEER_TIME_SCALE=<x>` sets the initial value.
- FPS in the manager counts frames through `beer_present_bd12_image` (BD12 games); the legacy D3D11 renderer path (Sekiro) does not report fps yet.
- Verified with RE8: socket present, status/settings/set all answer, 120 fps unaffected. Not yet verified in-game: that RE8 visibly slows down at 0.5x.

### Prefixes in ~/.beer, hardware spoofing (2026-10-25)
- New prefixes live in `~/.beer/prefixes/<name>`; `~/.beer/trash` receives removed ones (the manager never deletes a prefix). The loader's default prefix is `~/.beer/prefixes/default`, falling back to the old `~/.local/share/beer/prefixes/default` when only that exists, so current saves keep working until migrated (the manager's "Move to ~/.beer" does an atomic move). Manager: Prefixes page (create with the same skeleton the loader makes, clone = copytree, open folder, move legacy, trash) and a per-game prefix selector; launches pass `--prefix=<path>` explicitly.
- Spoofing (env vars, API-level only; CPUID and the real renderer are untouched): `BEER_SPOOF_GPU_NAME/_VENDOR/_DEVICE` (hex) `/_VRAM_MB` applied inside `beer_vulkan_host_gpu_info` (so DXGI adapter desc and EnumDisplayDevices agree, verified: GoT's "Current GPU" message shows the spoofed name); `BEER_SPOOF_CPU_NAME/_VENDOR/_THREADS/_MHZ` feed `HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0` (real values from /proc/cpuinfo by default now) and the processor count in GetSystemInfo/GetLogicalProcessorInformation. Registry seed no longer disappears with `BEER_FAKE_STEAM_REGISTRY=0` (only the Steam keys do). The CPU registry values are not yet verified against a game that reads them. Manager presets: 8 GPUs, 6 CPUs, plus custom entries.

### Frame cap + memory accessor (2026-10-26)
- Frame cap: control setting `fps_limit` (int, 0 = off, max 1000, `BEER_FPS_LIMIT=<n>` for the initial value), enforced by `beer_control_frame_limit_wait()` called per presented frame in `beer_present_bd12_image` (coarse nanosleep then a short spin; real monotonic clock, not the scaled game clock). Verified on RE8: cap 60 -> 59.9 fps. Covers BD12 (D3D12) games only; the legacy D3D11 renderer path is not capped. Manager: Off/30/60/90/120/144 buttons + spin on the running card, plus a starting cap per game.
- Memory accessor (`platform/beer_memory.c`, built with SSE through its own Makefile rule because of strtod/strtof): control commands `mem_regions, mem_read, mem_write, mem_scan, mem_next, mem_results, mem_reset, mem_values, mem_set, mem_freeze, mem_unfreeze, mem_frozen`. All access goes through `/proc/self/mem` (pread/pwrite), so unmapped addresses return an error instead of faulting the game, and writes also reach read-only pages. Scan session lives in the loader (<= 4M candidates, previous values kept for changed/unchanged/increased/decreased). First scan skips /dev, nvidia and memfd mappings; i32 writable scan of RE8 took ~5 s. Freeze = a thread rewriting the value every 8 ms (max 64). Types: i8 i16 i32 i64 f32 f64 str bytes. Exact float scans tolerate typed-text rounding.
- Manager: "Memory…" button on a running game opens `manager/memory_window.py` (Scan with First/Next scan, results with live values + Set + add to watch; Watch list with Set/Freeze; Hex view with write). Scans run off the UI thread on their own socket (120 s timeout). Watch addresses are not persisted (they change per run). Not done: pointer scans, unknown-initial-value scans, code disassembly.
- Known open: RE8 does not resume cleanly after "Pause game time" (user report, not investigated).

### Unknown-value scans and the in-game overlay (2026-10-26)
- Unknown initial value scan (`mem_scan` with `"unknown":true`, numeric types): snapshot of all scannable memory (cap 2.5 GB, `truncated` flag when regions were skipped) + one "still a candidate" bit per element; `mem_next` modes exact/changed/unchanged/increased/decreased filter it in place (updating the stored values) and it collapses into the normal candidate list as soon as <= 4M candidates remain. RE8 test: 631M candidates -> 292k after one "changed" pass (about 2 s per pass). Manager: "Unknown initial value" switch in the Scan tab.
- Overlay (`platform/beer_overlay.c`, `platform/overlay_font.h` generated by `tools/gen_overlay_font.py` from DejaVu Sans Mono at 14/20/28 px): two CPU-rendered boxes (Resources: FPS, frame time, CPU, RAM, threads, game speed, uptime; Pinned memory: live values of pinned addresses). `record_overlay()` in `renderer/vulkan/vulkan_presenter.c` copies them from a persistent host-visible buffer onto the swapchain image after the frame blit (both the direct-image/D3D12 path and the RGBA path). Boxes are OPAQUE (the presenter only has transfer operations, no blending pipeline; real transparency would need a compute/graphics pass on the swapchain image). Hotkey: handled in `collect_native_window_events` via `beer_overlay_hotkey_event` (keysym of the unshifted key + Shift/Ctrl/Alt mask, default F10), the event never reaches the game; held-key repeats do not re-toggle.
- Control commands: `overlay_get`, `overlay_set` (flat keys: visible, hotkey_keysym, hotkey_mods (1 shift, 4 ctrl, 8 alt), panel_color/text_color/accent_color (hex strings), fields ("fps,frametime,cpu,ram,threads,speed,uptime"), res_/pin_ enabled/x/y/size; x,y are fractions of the screen for the box's top-left corner), `overlay_toggle`, `overlay_pin {addr,type,label}`, `overlay_unpin`, `overlay_pins`. Pins live only in the loader process (max 16), so they must be set up again after a restart, as requested. `BEER_OVERLAY_JSON` carries the initial flat config; `BEER_OVERLAY_DUMP=<dir>` writes the rendered boxes as PPM (debug).
- Manager: Overlay page (`manager/overlay_page.py`): shortcut capture, drag-and-drop layout canvas (1920x1080 reference preview using the real font cell sizes), per-box enable/size, resource fields, colours; config in `~/.config/beer/overlay.json`, pushed live to every running game and passed at launch. Memory window: pin buttons on scan results and on watch-list rows (with an overlay label). Verified in code and via dumps (boxes render correctly: see BEER_OVERLAY_DUMP); on-screen presence in the game window still to be confirmed by the user.

### Scan thresholds and CPU percentage (2026-10-26)
- `mem_next` accepts an optional `threshold` (decimal) for the changed/increased/decreased modes: the new value must differ from the previous one by at most that amount (`|delta| <= threshold`; increased and decreased also keep their direction). Without it behaviour is unchanged. Works for list scans and unknown-value snapshots (`step_matches()` in beer_memory.c). Verified on a controlled word (DOS stub of RE8's exe, restored afterwards): 100->105 increased passes at threshold 5, fails at 4.9; decreased 100->95 fails at 4, passes at 5; changed 100->90 fails at 9, passes at 10; unchanged values never match changed. Manager: optional "Threshold" field in the Scan tab.
- CPU readings were process CPU time divided by wall time, i.e. percent of ONE core (a busy multi-threaded game reads 100+%). The status reply, the manager card and the overlay now show the share of the whole machine plus the cores' worth in brackets (`CPU 8.7% (1.7 cores)`); status gained `cpu_cores`.
- Scan change limits (2026-10-26): `mem_next` now takes `at_least` (smallest step) and `up_to` (largest step; `threshold` is kept as an alias), either or both, for changed/increased/decreased, list and snapshot scans. Verified on a controlled word: all 11 cases match the expected result (e.g. increased 100->105 passes at_least 5, fails at_least 6; at_least 3 + up_to 7 passes; at_least 6 + up_to 9 fails). Manager: two optional fields, "Change at least" and "Change up to".

### Memory: apply to all + manual removal (2026-10-26)
- `mem_set_all {value}` writes a value (in the scan's type) to every result of the list (refuses while the scan is still an unknown-value snapshot: narrow it down first); `mem_remove {addrs:[..]}` drops results from the list (<= 64 per call), so later Next scans ignore them. Manager: "Apply to all results" row with a confirmation showing the count, and a remove button on each result row (the manual removal updates the count). Verified: remove drops exactly the chosen address and the other results are kept; set_all errors without an active list scan.
- Test slip to remember: while testing I called `mem_set_all` on a session that still held 4 matches (3 planted words + 1 unknown address elsewhere in the RE8 test process) to probe the error path, so it really wrote there. Only a throwaway test process was affected (title/loading, no saves), and it was killed. Lesson: probe error paths with `mem_reset` first, and a controlled value must be verified to match only the planted addresses before any write-all.

### Snapshot coverage, value condition, window lifetime (2026-10-26)
- The unknown-value snapshot used to stop at 2.5 GB, which on RE8 was only part of the 6.7 GB of writable mappings (user suspicion confirmed: values were being missed, `truncated` was true). Snapshot copies now live in an unlinked temp file under `~/.cache/beer` (`BEER_SCAN_TMPDIR` overrides; needs free disk space + 2 GB, falls back to malloc) and the cap is 12 GB, so RE8's writable memory is covered completely (6,783 MB scanned, nothing truncated, ~5 s). Replies carry a `coverage` object (scanned/readonly/device/huge/limit MB) and the manager prints what was scanned and what was skipped and why: read-only memory (when "Writable memory only" is on), device/GPU mappings (/dev, nvidia, memfd; about 0.6-0.8 GB on RE8), regions over 24 GB, snapshot limit. Still not covered by design: unaligned values, memory allocated after the snapshot, str/bytes types in unknown scans.
- Value condition: `cond` (lt/le/gt/ge/eq) + `cond_value` on `mem_scan` and `mem_next` keeps only elements whose (new) value satisfies it, numeric types, also during the unknown snapshot (bits are only set for matching elements, so `>= 0` removes negatives immediately). RE8: 1.76 G candidates -> 1.84 G for `>= 0`, 169 M for `> 0`; chained "changed and < 1000" -> 1.8 M. Manager: "Only keep values that are…" row with the comparison and value.
- The Memory window now closes by itself when its game exits (pid check + socket existence every 0.7 s).

### Final-image pass, screenshots, manager storage in ~/.beer (2026-10-26)
- `renderer/vulkan/vulkan_post.c` (+ shaders `post_effects.comp`, `post_overlay.comp`, compiled by `tools/gen_spv_header.py` with glslc into `post_*_spv.h`): compute passes between the frame copy into the presenter's upload image (now created with STORAGE usage) and the swapchain blit. Pass 1 (effects): sharpen, white balance, brightness/contrast/gamma, saturation/vibrance, colour-vision correction (daltonize) or simulation (protan/deutan/tritan), vignette, film grain, letterbox, parameters as milli ints in push constants. Pass 2: blends the overlay boxes with real per-pixel alpha (opacity setting), scaled into source pixels if the window differs from the game. Screenshot: the finished image (before or after the overlay for "clean") is copied to a host buffer, collected after the presenter's next fence wait and PNG-encoded on a thread (zlib, `-lz`), saved to `~/Pictures/Beer/<game>-<time>.png` at the game's resolution. Nothing runs (and nothing is touched) when all effects are neutral, the overlay is hidden and no screenshot is pending; the old opaque overlay copy remains the fallback (also for direct-blit BGRA frames, which skip the post pass). `BEER_NO_POST=1` disables it.
- Control commands: `post_get`, `post_set` (brightness, contrast, gamma, saturation, vibrance, sharpen, vignette, grain, temperature, colorblind 0-6, cb_strength, letterbox, shot_keysym, shot_mods), `screenshot {clean}`; `BEER_POST_JSON` for the initial values; screenshot hotkey (default F12, never reaches the game). Overlay gained `opacity` (default 0.85) with per-pixel alpha in `beer_overlay.c`. Verified on RE8 via the screenshots themselves: grayscale+vignette+contrast applied, translucent overlay visible in the presented frame, clean shot without overlay, plain shot unchanged; this also confirmed the overlay really is on screen.
- Manager: new Display page (`manager/display_page.py`: sliders, colour-vision mode, screenshot shortcut + buttons, folder), overlay opacity slider, Memory window "Pinned" tab (rename/remove pins, live values), per-game "Loader options" (presenter, present mode, and a switch for every supported option: --renderer=vulkan, BEER_NO_RT, BEER_NO_POST, BEER_D3D11_BD11, BEER_FAKE_STEAM_REGISTRY=0, BEER_EXECUTABLE_TLS, BEER_ENABLE_KNOWN_TARGET_PATCHES, BEER_ENABLE_TRANSACTION_PATCHES, BEER_PRESENTER_CPU_STAGING, BEER_BD12_FPS, BEER_ALLOW_180_BASE, BEER_DXR_PROBE). All manager files now live in `~/.beer` (library.json, manager.json, overlay.json, display.json, logs/); old `~/.config/beer` files are copied once, never deleted. Live frame cap and game speed changes on the running card are saved into the game's library entry so they apply on the next launch (pause is not saved).

### Overlay metrics and the shader-constant finder (2026-10-26)
- Overlay fields added: GPU usage, VRAM (used/total plus "this game" on NVIDIA), clock (time of day), frame-time graph (bars of the last frames, green <= 16.7 ms / yellow <= 33.3 ms / red above, dim 60 fps guide line, scale >= 33 ms), via `platform/beer_gpu_stats.c` (NVML loaded at run time: util, memory, per-process memory with `nvmlDeviceGetGraphicsRunningProcesses_v3`; AMD fallback through sysfs, polled once a second by a thread). The overlay field list is now parsed as exact comma-separated names (substring matching confused "ram" and "vram"). Verified on RE8 through the box dump: GPU 50%, VRAM 4776/16376 MB, this game 3453 MB, clock, graph.
- Shader-constant engine `graphics/d3d12v/bd12_cbtweak.c`, hooked in `resolve_set_impl` (bd12_bind.c) for every CBV that has a CPU-visible `source_buffer` (root CBV or CBV table descriptor; root constants are not covered) and advanced per present from `bd12_trace_frame_advance`. Capture (`gfx_capture on`) keeps the first 4 KB of the first draw per (PSO shader hash, stage, slot, bound size) each frame (RE8: 573 distinct buffers, none GPU-only). The bound size is mostly 65536 because root CBVs only know the rest of the buffer, capped at the uniform limit. Commands: `gfx_capture, gfx_cbs, gfx_cb_read, gfx_scan, gfx_next {mode exact|changed|unchanged|increased|decreased, value, at_least, up_to}, gfx_results, gfx_scan_reset, gfx_tweak_set {id+offset+scope | explicit pso/stage/reg/space/size/offset, mode set|scale|add, value, label}, gfx_tweak_update/remove/enable, gfx_tweaks`. Tweaks overwrite a float in the CBV's memory when the draw is recorded (before the GPU reads it); scale/add keep the game's original value per address so they never compound on static buffers; the captured sample is taken before tweaks. `hits` = draws touched last frame. Tweaks need no capture, so saved ones work with the window closed. Limits: constants the game writes after the draw is recorded are not overridden, root constants and GPU-only buffers are invisible, per-object buffers look "changed" every frame (narrow with "stayed the same" rounds), only the first 1024 floats of a buffer are scanned. Verified on RE8: scan of 559k floats, filtering, 64 tweaks applied (256 hits) and removed, restore of saved tweaks.
- Manager: `Graphics…` button on the running card opens `manager/graphics_window.py` (separate from Memory): Start here (plain-language explanation, recipes for flashlight/brightness/sun/fog/general, Start watching -> snapshot -> "It changed / went up / went down / stayed the same" with coaching hints and optional size limits), Candidates (÷2, ×2, Zero tests with Undo, Save… with a name and scope), My tweaks (per-game list with enable switch, Multiply/Add/Set, slider/number, live hits, delete), Browse (every constant buffer and its live floats). Saved tweaks live in `~/.beer/tweaks/<exe>.json` and are re-applied on every launch (PSO hashes are stable), test tweaks are undone when the window closes, and watching stops when it closes. A smoke test drove the wizard against RE8 without errors.

### Pause no longer hangs RE8 (2026-10-26)
- Symptom: "Pause game time" slowed RE8 to ~6 fps (clock frozen, then 1/1000 speed) and after resuming the game hung for good (all 68 threads idle in waits/sleeps, no CPU). Reproduced on a private test copy: with a fully scaled clock 5 of 6 runs hung, nondeterministically (one variant that looked fixed was luck). Leaving individual clocks unscaled showed only QPC matters for pausing; the cause is code seeing a frozen or near-frozen QPC (zero frame deltas, spin loops waiting for the counter to move, NaN/inf poisoning of adaptive systems).
- Fix (`platform/beer_time.c`): pause = clocks frozen AND any thread that calls the performance counter or tick count is parked on a condition variable until resume, so no game code ever observes a frozen clock; time stays continuous across resume. KUSER_SHARED_DATA is not gated (its updater just stops advancing). The wall clock (GetSystemTimeAsFileTime) is left on the real clock. Verified: 5/5 pause+resume runs OK, frames while paused = 0 (a real freeze), 700+ frames in 3 s after resume. Speeds other than pause were never affected.
- Diagnostics added: `kill -USR1 <pid>` makes every thread print host call chain (module offsets; resolve with `addr2line -f -e loader <offset>`), the guest RVA of its last API call, and what it is blocked on (Sleep ms / WaitForSingleObject handle+timeout, thread-local `g_dbg_wait_*`). `BEER_TIME_RAW=qpc,tick,kuser,filetime` leaves individual clocks unscaled. Lesson: API tracing (`BEER_API_TRACE`) itself crashed the game with a stack-smashing error in this scenario; use the USR1 dump instead.
- Process lesson: test scripts must pick the control socket by the PID of the game they launched (never the first socket in the directory), because the user may have their own game running; verified from the user's log that none of my tests touched their session.

## DXR (ray tracing) in BD12 — session notes

Status: state objects, shader identifiers, SetPipelineState1, DispatchRays implemented; **DispatchRays itself is untested** (RE8 only dispatches rays in gameplay, not at title/menu).

- Enable: `BEER_DXR=1` (or `BEER_DXR_PROBE=1`) advertises OPTIONS5 tier 1.1; SM 6.6 via `BEER_DXR_PROBE_SM=66`. RE8 needs `RayTracing=true` in its config.ini — only change it through `scratchpad/rt_run.sh` (backs up and restores).
- `graphics/d3d12v/bd12_rtpipe.c`: blob interning (RE8 makes ~2374 state objects from 66 libraries), lazy build on first GetShaderIdentifier/dispatch, real Vulkan group handles (32 B) as identifiers, shared descriptor layout (set 0 from global root sig like compute + bindless mirror set 1), `bd12_cmd_dispatch_rays` -> `vkCmdTraceRaysKHR`.
- COM: `ComStateObject` (ID3D12StateObject + embedded ID3D12StateObjectProperties) in bd12_com.c.
- Translator: `beer_d3d12_dxil_translate_library` (all entry points, shared bindings); BD12Descriptor is 128 bytes (SBT descriptor shift 7); AS SRV descriptors (`BD12_DESC_SRV_AS`).
- RE8 facts: local root signatures are empty (SBT record = identifier only). Local root signatures with parameters are NOT supported yet (logged) — Ghost of Tsushima will likely need them.
- Debug: `BEER_DXR_DUMP=<dir>` dumps state objects + DXIL libs; `tools/dxr_probe.c` offline converter test (396/396 entry points OK).
- Result: RE8 with RT on creates 66 Vulkan RT pipelines with no failures.

## RE8 loading-screen GPU fault (open, parked 2026-10-26)

Symptom: RE8 freezes (0% CPU, frame counter stuck) or crashes at the loading screen before gameplay. Kernel log shows `NVRM: Xid 31` (MMU fault, GR0_PBDMA0/HUBCLIENT_ESC, VIRT_WRITE at 0x0), sometimes Xid 11/69 (invalid push buffer / class error); the process then shows "device lost" or just hangs.
- NOT caused by: DXR/RT work (reproduces with RT disabled), overlay, final-image pass (BEER_NO_POST), MangoHud, GPU spoof, --prefix, control-socket polling, CPU staging presenter, SYNC_SUBMIT. **The last commit (42a9289) freezes at the same place** (user test with a worktree build), so it predates today's work.
- It looked "manager only" because only a played session reaches the loading screen; idle launches sit at the title (but 2 of ~25 idle launches also hit Xid 69/11 around the intro->title transition). Launching from a terminal works for the user.
- Every captured failure: last BD12 submissions are a texture-streaming mip-chain upload (6x `copy-buffer-image` 1024..32) followed by fence-only submissions. Pattern points at corrupted/invalid command stream, not a shader.
- Hardening done meanwhile (harmless): deferred destruction of descriptor heaps, root signatures and command signatures (`bd12_com.c`); fence last-use tracking + wait before destroying a fence; `vulkan_post_forget_upload()` (cached view of a recreated upload image); SRW lock owner tracking and event details in the USR1 dump.
- Next step when resumed: run with `BEER_VK_CHECKPOINTS=1` (+ `BEER_BD12_FLIGHT_RECORDER=<dir>`), reproduce, `kill -USR1 <pid>` (or wait for "device lost") -> `[CKPT]` lines name the last draw/copy/dispatch the GPU reached (`graphics/d3d12v/bd12_ckpt.c`, marks come from `bd12_cmd_record_flight_op` and `record_dispatch`). Flight recorder files now also list each submission's fence waits/signals.
- Diagnostics added: USR1 dump prints SRWLOCK owner and event state; `kill -USR1` also dumps GPU checkpoints.

### DXR status for RE8 (parked 2026-10-26)
Works: state objects (66 permutations created at startup, pipelines built lazily), shader identifiers, SetPipelineState1/DispatchRays, BLAS/TLAS builds (774-instance TLAS, thousands of BLAS updates per run), AS descriptors, ray-query shaders accepted in ordinary compute/pixel shaders (`accel_ok=1`). Descriptor-lifetime crash fixed (`bd12_live.c`: live registry + per-object serial checked when resolving descriptors; stale descriptors act as null).
Not working: with `RayTracing=true` RE8 always dispatches ONE state object whose RG_Main is an empty function (lib 6fb64d023c9fc6e8, 3 descriptors) - 522240x1x1 and 2082240x1x1 each frame - so no RT GI/AO/shadow result is produced and the scene renders dark (RT reflections look fine). Tried without effect: RayTracingAOSetting=ON, GPU spoof (4090/24 GB), `BEER_DXR_FEATURES=1` (real OPTIONS/OPTIONS1/root-signature-1.1 values). The game picks the permutation itself; to continue, record the guest return address in `cl_rt_set_pso1` and read the game code that selects the state object.
Debug switches added: `BEER_DXR=1` (advertise tier 1.1), `BEER_DXR_PROBE=1` (logs), `BEER_DXR_LIST=1` (pipeline bindings), `BEER_DXR_FEATURES=1`, capture of RT dispatches via `BEER_BD12_CAPTURE_CS=d7a0`, `BEER_BD12_BIND_LOG=1`, `BEER_VK_CHECKPOINTS=1`.

## Performance pass (2026-10-26, RE8 gameplay, RT off)
Baseline: ~100 fps, GPU 55-70%, `resolve` (descriptor-set building) ~1.35 s per 2 s window (~700k calls, ~3400 per frame), loading hitches from heap creation (up to 387 ms/2 s window).
Changes:
- **Batched heap zero-fill** (`bd12_device.c`: `heap_zero_fill` / `bd12_zero_flush`): the per-heap command pool + fence + submit became one shared command buffer per batch on a device timeline semaphore; the batch is submitted at the top of `bd12_queue_submit` (and before a heap is destroyed). Heap create fell from ~387 ms to 2-27 ms per window: loading stutter essentially gone.
- **Lock-free live-object registry** (`bd12_live.c`, fixed 2M-slot table, writers locked, readers atomic) and a lock-free fast path in `bd12_image_ensure_initialized`: resolve 1.35 s -> 1.15 s per window.
- Profiler: new sections `alloc-set` and `update-sets` (driver cost of descriptor sets is only ~80 ms + ~140 ms per window; the rest of `resolve` is loader bookkeeping, ~1.6 us per call).
Result: ~132 fps, GPU 73-90%, no single hot thread (top thread ~60% CPU, 8 workers at 35-60%).
Ideas not done: cache candidate root parameters per shader binding (skip scanning all 13 root params per slot), reuse descriptor sets when bound state is unchanged, replace the per-submit `retire` timeline wait with a pipeline barrier, per-buffer view locks instead of device-wide `view_lock`.

## Sekiro on BD11 (`BEER_D3D11_BD11=1`)

- Black screen: `get_pso()` flushed the command list on every draw, so every draw was recorded without pipeline/targets and dropped. Flush removed.
- Garbled title (extra layers, duplicated letters): Sekiro uploads its UI mesh pool into DEFAULT vertex/index buffers with `UpdateSubresource(box)` on deferred contexts, passing a pointer to the START of the pool. The D3D11 runtime reads buffer data at `pSrcData + box.left` in that case, so `ctx_update` now offsets the source by `box[0]` for boxed buffer updates on deferred contexts (`BEER_BD11_NO_SRC_OFFSET=1` disables it). Title now matches Proton's.
- Debug env: `BEER_BD11_MAPLOG` (deferred map/unmap ranges, big-buffer creation/updates), `BEER_BD11_VBDUMP=<file>` (dump bound VB/IB mirror at the traced frame, needs `BEER_BD11_HOSTBUF=1`), trace now prints raw vertex dwords.
- Sekiro intro movie (Bink) froze: (1) `CreateMutex` returned one fake handle for every mutex and waits on it failed, so Bink threads spun; now real recursive owner-tracked mutexes (table of 65536; Sekiro creates >1000; `BEER_MUTEX_LOG`, `BEER_OLD_MUTEX`). (2) DirectSound `Unlock` blocked on the audio queue while Bink's audio thread held a Bink lock, starving the main thread; `beer_audio_submit_nowait` for DirectSound (ring size bounds the lead). Audio writes are also split into 20 ms pieces, prebuf=0, a watchdog flushes a stalled pa_simple_write (`BEER_AUDIO_DIAGNOSTICS` shows write age/played/queued).
- Window focus: SetFocus/SetForegroundWindow no longer steal focus after the user switched away; ShowWindow(SHOW) on a visible window no longer raises it.
- BD11 is the default D3D11 path (`BEER_D3D11_LEGACY=1` for the old one).
- Sekiro 3D world crash: the game's `longjmp` target frame lives on the host-call stack while the jumping code runs on the guest stack; `beer_rtl_unwind_helper` cannot walk across stacks, so RtlUnwindEx returned and the CRT looped into garbage (crash at RVA 0x269647e, rcx=0x56). Fallback: for STATUS_LONGJUMP (0x80000026) restore the registers straight from the jmp_buf (`[UNWIND] longjmp across stacks` in the log). Crash handler now prints raw stack words + guest return RVAs.
- BD11 compute: `Dispatch` now runs (`do_dispatch` in bd11_ctx.c uses `bd12_compute_pipeline_create_dxbc` + `bd12_cmd_dispatch_bound` through the BD11 resolve hook, global barriers around it). DispatchIndirect, UAV counters and ClearUAV are still missing; tessellation (HS/DS) draws are still skipped.
- Sekiro loading took 2000 ms/frame: `ctx_unmap` byte-scanned multi-MB streaming buffers (and `ctx_map` copied them) on every deferred `Map`, hundreds per frame. Deferred Map(DISCARD/NO_OVERWRITE/WRITE) now hands out a PROT_NONE scratch; first touch faults into `b11_lazy_fault` (hook in `on_crash`, filled from the live buffer or zeros) and Unmap only inspects dirty pages. Frame time 2000 ms -> ~18 ms.
- Persistent VkPipelineCache (`~/.cache/beer/pipelines-<vendor>-<device>-<driver>.bin`, `BEER_NO_PIPELINE_CACHE=1` disables); saved after 25 new pipelines (>=20 s apart) and at exit.
- Event/semaphore tables raised (131072/65536), semaphore slots reused: Sekiro panicked with "DLPlainConditionSignal: Failed Create Event" when the old tables filled.

## RDR2 bring-up (started 2026-10-26)

Entry point is `Launcher.exe` (Razor1911 launcher substitute, dynamic MSVC CRT), which is supposed to serve `\\.\pipe\RDR2Launcher_Pipe` and start `RDR2.exe` as a child. `RDR2.exe` itself is a statically linked, Arxan-style self-decrypting exe (file code is encrypted; disassemble from a live dump, e.g. `gdb -batch` with `handle SIGTRAP stop`, `dump binary memory`) plus `1911.dll` (crack, loads and attaches fine). Game uses `12on7\D3D12.DLL` (served by the fake D3D12, BD12 comes up fine on the RTX 2070 SUPER) and `vulkan-1.dll`/FSR/DLSS DLLs that are never touched so far.

Direct `loader RDR2.exe` findings, in the order the game hit them (all fixed generically unless marked):
- **`\\?\C:\...` paths** (`resolve_windows_host_path`): the Win32 file-namespace prefix was not stripped, so `CreateDirectoryW` of `\\?\C:\Users\Player\AppData\Local\Rockstar Games` failed and the game could not create `exit_file.dat`. `\\?\`, `\\.\` and `\??\` prefixes are now stripped for every caller of the resolver.
- **`GetPhysicallyInstalledSystemMemory`** was a zero stub; now returns installed RAM in KiB from `sysconf`.
- **`WSAStartup`** always returned wVersion 2.2. RDR2 asks for 2.0 and demands exactly 2.0 (`cmp al,2` / high byte == 0), otherwise it quits with "Game exited unexpectedly!" (rage fatal error file hash 0x82F6A12F line 0xFD; the same fatal-error dump goes to `%LOCALAPPDATA%\Rockstar Games\Red Dead Redemption 2\exit_file.dat`). wVersion is now the requested version capped at 2.2 (1.x capped at 1.1).
- The int3/SIGTRAP at RVA 0x25b520d seen in the first runs is just the instruction after the game's `exit(0)` call (the process was already dying), not a trap check.
- Next failure (open): `ERR_NO_LAUNCHER: Please run Red Dead Redemption 2 from the Rockstar Games Launcher`. The game looks for a launcher process (`WinVerifyTrust`, `CreateToolhelp32Snapshot`/`Process32First`), reads `HKLM\SOFTWARE\WOW6432Node\Rockstar Games\Launcher\InstallFolder` (`RegGetValueW`) and tries `ShellExecuteExW`. Those are zero stubs today, so RDR2 has to be started through `Launcher.exe`.

Diagnostics added: `BEER_DEBUG_CRASH=1` now also prints every stack word that points into the main image as a candidate return address (`stack+0x.. -> image RVA 0x..`), useful for packed games with no unwind data until decrypted.

Launcher.exe status: it imports the dynamic CRT (UCRT api-sets, `VCRUNTIME140`, `VCRUNTIME140_1`, `MSVCP140` iostreams, C++ exceptions), D3D12/DXGI/DComposition and winmm. Without the Microsoft runtime DLLs the loader stubs them to 0 and the process spins in `__C_specific_handler` forever (30M log lines in 30 s). The loader already supports bundled runtime DLLs through `BEER_DLL_PATH` (default `~/.local/share/beer/runtime`, see the RE4 notes above), but that directory does not exist on this machine. Wine's builtin `ucrtbase`/`msvcp140`/`vcruntime140_1` from `~/.wine` were tried and are NOT suitable: they import `__wine_dbg_header`/`__wine_dbg_output` from ntdll and then crash in `EnterCriticalSection` on statically initialised Wine critical sections. Genuine Microsoft copies are needed (RE8's `Win64/` folder has them), then the remaining work is multi-process support (`CreateProcess` of a second loader, named pipes, Toolhelp snapshots, registry values).

Build note: `third_party/` is gitignored; `third_party/dxil-spirv` must be cloned and `make dxil-spirv` run before `make` links (the `.d` files depend on `dxil_spirv_c.h`).

### RDR2 bring-up, session 2 (2026-10-26): launcher path, runtime DLLs, multi-process, graphics probes
Everything below is generic loader work; RDR2 is only the test case.

**Runtime DLLs.** `~/.local/share/beer/runtime/` now holds genuine Microsoft `ucrtbase.dll`, `msvcp140.dll`, `vcruntime140.dll`, `concrt140.dll`, `vccorlib140.dll` (extracted from the 2017 vc_redist) and `vcruntime140_1.dll` (from `~/.wine`, it has no Wine-specific imports). `api-ms-win-crt-*` imports of guest DLLs load `ucrtbase.dll` lazily (`g_loading_ucrtbase` guard). Guest DLL `DllMain` calls are now dependency ordered (1911.dll crashed in static init when its CRT had not initialised yet). `RtlPcToFileHeader` also searches guest DLLs (msvcp140's `__ExceptionPtr` copy faulted on a null image base). Any `oo2core_*_win64.dll` is now treated as the required real Oodle DLL (was hard-coded to one version).

**Multi-process model** (`platform/win32_process.inc`). A guest process is a host loader process (pid = host pid). `CreateProcessA/W` resolves the exe (MZ magic check), builds `loader [forwarded -- options] --cmdline=<full command line> <exe>` and `posix_spawn`s `/proc/self/exe`; `GetCommandLineA/W` and the PEB command line come from `--cmdline`. Process handles are `0xD1000000+`, snapshot handles `0xD2000000+`. Each loader writes `$XDG_RUNTIME_DIR/beer/<pid>.proc` (ppid, exe name, Windows path, image base) so `CreateToolhelp32Snapshot`/`Process32First/Next(W)`, `OpenProcess`, `GetProcessId`, `GetExitCodeProcess`, `K32EnumProcessModules(Ex)`, `GetModuleFileNameEx`, `GetModuleBaseName`, `QueryFullProcessImageName`, `GetProcessImageFileName` work across processes (stale files from crashed loaders are cleaned by the snapshot). `TerminateProcess` kills a child. Named pipes are `AF_UNIX` sockets in `$XDG_RUNTIME_DIR/beer/pipe-<name>.sock` (`CreateNamedPipe`, `ConnectNamedPipe` incl. overlapped, implicit accept on first read/write returning ERROR_PIPE_LISTENING until a client connects, `CreateFile("\\.\pipe\..")` client, `WaitNamedPipe`, `PeekNamedPipe`, `SetNamedPipeHandleState`, `DisconnectNamedPipe`). With this the Rockstar launcher check passes: RDR2.exe is started by `Launcher.exe`, finds its parent via Toolhelp, `RegGetValue(HKLM\SOFTWARE\Rockstar Games\Launcher, InstallFolder)` (seeded with the exe's folder; `RegGetValueA/W` added) and loads its rpf archives.

**Other fixes found on the way.** `SHGetFolderPath` CSIDL 0x05/0x28/0x23/0x24 (Documents, profile, ProgramData, Windows) were wrong or missing; `RegisterClassA/W` were zero stubs (only the Ex variants worked, so a plain-class window never got created); `QueryDisplayConfig`, `GetDisplayConfigBufferSizes`, `DisplayConfigGetDeviceInfo` (source name, target name, preferred mode, adapter name, base type, advanced colour = off, SDR white level) and `GetDpiForMonitor` were zero stubs that left their outputs unwritten, which made RDR2's monitor enumeration loop and then crash (`platform/win32_display_config.inc`); `Direct3DCreate9`/`Direct3DCreate9Ex` return a minimal adapter-query-only `IDirect3D9Ex` (`platform/win32_d3d9.inc`, `CreateDevice` reports D3DERR_NOTAVAILABLE); `GetPhysicallyInstalledSystemMemory`, `WSAStartup` (see above).

**NVAPI** (`platform/win32_nvapi.inc`). `nvapi_QueryInterface(id)` was missing, which made RDR2 stop with "Minimum Recommended Hardware Check Failure ... requires driver 511.79 or newer". It now serves Initialize, Unload, GetErrorMessage, GetInterfaceVersionString, SYS_GetDriverAndBranchVersion (driver from `/proc/driver/nvidia/version`, 595.91 -> 59591, `BEER_SPOOF_NVAPI_DRIVER` overrides), EnumPhysicalGPUs, GPU_GetFullName / GetPCIIdentifiers / frame buffer size / GPU type / system type / bus id, EnumNvidiaDisplayHandle. Initialize fails with NVAPI_NVIDIA_DEVICE_NOT_FOUND when the (possibly spoofed) vendor is not 0x10de. Unknown ids are logged once as `[NVAPI] interface 0x... is not implemented`. RDR2 asks for 0xAD298D3F, 0x33C7358C, 0x593E8644, 0x34EF9506, 0xC7026A87, 0xDCB616C3, 0xAE457190, 0x1E9D8A31 (not identified yet; all optional so far).

**Where RDR2 stands.** Launcher -> RDR2.exe -> rage init -> hardware check passes -> graphics: it probes both the D3D12 adapter (`12on7\D3D12.DLL`, BD12 device comes up, `CheckFeatureSupport` runs) and the Vulkan adapter (`vkCreateInstance` through the mapper below succeeds, `vkEnumeratePhysicalDeviceGroups`, `vkGetPhysicalDeviceProperties(2)` and memory properties are called). It then never calls `vkCreateDevice`/`vkCreateWin32SurfaceKHR`: with `kSettingAPI_Vulkan` the process crashes in its own code (null object, RVA 0x2c8363f and following, ends in `__fastfail`), with `kSettingAPI_DX12` it shows `ERR_GFX_D3D_INIT`. The cause is not found yet; the first thing to check is the result of its Vulkan physical-device selection and what the D3D12 adapter is missing (SM 6.6 / ResourceBindingTier, see the GoT notes above). `system.xml` lives in the prefix (`Documents/Rockstar Games/Red Dead Redemption 2/Settings/system.xml`, copied from the Steam compatdata); the DX12 variant is saved next to it as `system.xml.dx12.bak`.

### Vulkan-on-Vulkan mapper (2026-10-26)
Native Vulkan games get the same manager features as the D3D12 core. Files: `renderer/vulkan/vulkan_bridge.c` (the built-in `vulkan-1.dll`: Microsoft x64 -> System V ABI thunks, instance/device/layer/surface translation, see its header comment) and `renderer/vulkan/vulkan_map.c` (what Beer does to the calls).

Why not share the loader's Vulkan device like BD12 does: the shared device has one queue and a fixed extension list, a Vulkan guest chooses its own extensions, features, queues and threads. So the guest owns its `VkInstance`/`VkDevice` and the mapper intercepts:
- `vkQueuePresentKHR` (frame boundary): `beer_control_note_frame()` (fps counter, overlay frame graph), `beer_control_frame_limit_wait()` (live frame cap), then, when effects, the overlay or a screenshot are active, the same compute passes the D3D12 presenter uses (`vulkan_post_apply`, re-bound to the guest device with `vulkan_post_bind_device`) are recorded and submitted on the presenting queue (waits for the guest's semaphores, signals its own, the present waits on that). When nothing is active the recording is dropped and the present is untouched.
- `vkCreateSwapchainKHR`: adds `TRANSFER_SRC|DST` usage when the surface supports it (falls back to the exact create-info when the driver refuses). The format is never changed. RGBA8 UNORM/sRGB: raw `vkCmdCopyImage`; BGRA8 UNORM: blit (swizzles); BGRA8 sRGB: raw copy into a BGRA8 UNORM staging image, then blit (no sRGB decode/encode). Other formats (HDR, 10-bit, float) run without effects. A first attempt that re-created sRGB swapchains as UNORM + mutable format was dropped because a guest that clears or blits straight into the swapchain image would lose the sRGB encode.
- `vkGetPhysicalDeviceProperties(2/2KHR)` and `vkGetPhysicalDeviceMemoryProperties(2/2KHR)`: `BEER_SPOOF_GPU_NAME/_VENDOR/_DEVICE/_VRAM_MB` (shared helper `beer_vulkan_gpu_spoof`, DXGI uses the same one).
- `vkGetDeviceQueue(2)` / `vkDestroyDevice` / `vkDestroySwapchainKHR`: queue->family registry and cleanup.
Everything else is forwarded through the ABI bridge.

Verified with `tests/vulkan_guest/vkclear.exe` (freestanding Windows exe: window, instance, device, swapchain, clear + present; build with `tests/vulkan_guest/build.sh`, needs clang + lld-link + llvm-dlltool; run `./loader --cmdline='vkclear.exe [srgb] frames=N' tests/vulkan_guest/vkclear.exe`): channel order and values correct for BGRA UNORM and BGRA sRGB swapchains (sRGB clears come out sRGB-encoded), brightness and colour-blind effects change the output, `screenshot` (clean and with overlay) writes the PNG, the overlay box is drawn, `fps_limit` 60 gives 60.0 fps (uncapped ~180), the Khronos validation layer (`VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation`) reports nothing from the mapper (only the test's own semaphore reuse).

Debugging: `BEER_VKBRIDGE_TRACE=1` logs every entry point the guest resolves, `=2` also logs every call (`[VKCALL] name`, floats variants are not traced); `BEER_NO_POST=1` disables the swapchain/effects hooks; `BEER_ALLOW_GUEST_VULKAN=1` uses a guest-provided `vulkan-1.dll` instead; `BEER_GUEST_VULKAN=0` hides Vulkan from guests. Not done: multi-swapchain presents (effects skipped), HDR swapchains, pause/time-scale (handled by the time layer, not the mapper), tweaks for guest pipelines (the constant-buffer tweak tool is D3D12 only), `VK_KHR_present_wait`/present-id pass through untouched, guest debug callbacks and layers are dropped, allocators are ignored.

Gotchas found:
- `make clean` removes the tracked `renderer/vulkan/shaders/*.spv` and `glslc` (a path into another machine's NDK) is missing here, so the next `make` fails until they are restored with `git restore -- renderer/vulkan/shaders/*.spv`. Something ran `make clean` three times during this session while the game was running (not this session's commands); do not run it here.
- The freestanding test exe must be built with `-O0`: with `-O1` clang kept a struct in a stack slot that it also used for a spilled xmm register in the loop (the guest saw its `VkCommandBufferBeginInfo` zeroed on the second frame). If a Windows guest ever shows this, check the guest's own stack slot reuse before suspecting the bridge.

### RDR2 bring-up, session 3 (2026-10-26): non-determinism, stack/ABI bugs, audio, window
RDR2 now gets through input, Vulkan device + swapchain creation, the first presents (mapper active) and audio init; the next failure is the game's window/display-mode selection (below). Findings, all generic:

- **Runs were non-deterministic because of ASLR.** The game took different graphics start-up paths depending on where the host placed heaps/stacks (about 70 % of runs never reached `vkCreateDevice`). `main()` now re-execs once with `personality(ADDR_NO_RANDOMIZE)` (set `BEER_ASLR=1` to keep randomisation). With it every run takes the same path; gdb sessions match normal runs.
- **`InitOnceExecuteOnce` was not thread safe** (a second thread returned while the callback was still running, the callback's result and context were ignored). Now blocks other callers until the callback finished, stores the context, and a failed callback leaves the once retryable.
- **`impl_XInputGetState/SetState` "disconnected" overran the guest stack.** One shared function memset 16 bytes into the caller's buffer, but `XInputSetState` passes a 4-byte `XINPUT_VIBRATION`; the memset clobbered a saved `rsi` in RDR2's frame (loop counter garbage, crashes at 0x14263cdda). Real XInput does not touch the buffer on failure; neither do we now.
- **Vulkan calls run on the thread's host call stack.** Guest worker threads can have small stacks and Vulkan drivers use a lot; every thunk (forwarded command or Beer's own override such as `vkQueuePresentKHR`) now enters through `beer_vk_common`, which switches to `g_host_call_stack_top`, copies the 12 stack-argument slots, calls, and returns on the guest stack. Thunks carry a `{host, entry, name}` record (`VkThunk`) instead of embedding the target.
- **DXGI/Vulkan device pairing.** RDR2 finds the Vulkan device whose `VkPhysicalDeviceIDProperties::deviceLUID` equals the DXGI adapter LUID (it compares the sign-extended 32-bit low part against the full 64-bit LUID). Linux drivers report no LUID, so the mapper reports the DXGI one (only for the host GPU, not for llvmpipe), and Beer's LUIDs now have HighPart 0 (`vendor<<16|device`, positive).
- **`CM_Get_Device_Interface_List*`** (cfgmgr32) are still zero stubs; the game only uses them to read VRAM through D3DKMT, which also fails, harmlessly.
- **WASAPI**: RDR2's audio mixer needs `IMMDevice::OpenPropertyStore` (friendly name), `IMMDevice::GetId`, and `IAudioClient::GetService(IAudioSessionControl)`. Added minimal `IPropertyStore` and `IAudioSessionControl` objects; unsupported interface requests are now logged (`[WASAPI] ... E_NOINTERFACE`).
- **DPI APIs**: `AdjustWindowRectExForDpi`, `GetDpiForSystem/Window`, `EnableNonClientDpiScaling`, `SetDialog*DpiChangeBehavior`, `SetProcessDpiAwareness(Context)`, `SetProcessDPIAware`, `GetThreadDpiAwarenessContext`, `AreDpiAwarenessContextsEqual` (96 dpi, identity scaling).
- **Zero-sized `CreateWindowEx`** (engines create hidden 0x0 probe windows) no longer fails; the native window gets at least 1 px.
- Diagnostics added: `BEER_CRASH_CODE`, `BEER_CRASH_RANGES=START:LEN,...` (hex dumps of guest memory at the first fault: pipe through `xxd -r -p` + `objdump -D -b binary -mi386:x86-64 --adjust-vma=`), `BEER_DUMP_RANGE`, `BEER_VKBRIDGE_TRACE=1|2|3` (resolves / every call with the guest return address / plus call-site code), `BEER_WINDOW_DIAGNOSTICS`, `[STUB]` lines show the caller address, `[NVAPI]` unknown interfaces. Debugging recipe that worked: gdb with `set follow-fork-mode child` + `follow-exec-mode same`, a Python breakpoint on `beer_vkbridge_trace_call` that creates the real probes on its second hit (hardware breakpoints cannot be set before the guest image is decrypted; there are only 4), watchpoints via `gdb.Breakpoint(expr, gdb.BP_WATCHPOINT, gdb.WP_WRITE)`.

**Open (next step).** The game computes its window from the display-mode record `adapter+0x198+output*0x110` (RECT at +0x40: left, top, right, bottom). Its display match function (0x1426d5f60, QueryDisplayConfig/EnumDisplayDevices based) returns false here, so the fallback fills the RECT with uninitialised data and `CreateWindowExW` gets garbage x/y/w/h (then `ERROR:FFFFFFFF`, hash 0xE1BD3165 line 0x30F). d5f60 must return true on Windows; find which comparison fails (candidates: source-name vs `EnumDisplayDevicesW` name, the `PCI\VEN_xxxx&DEV_xxxx` parse against the DXGI adapter desc at +0x100/+0x104, `DisplayConfigGetDeviceInfo` types the game asks for).

### RDR2 bring-up, session 4 (2026-10-26): the game renders
With the fixes below RDR2 (Vulkan API, `Launcher.exe`) creates a 2560x1440 window, a Vulkan device and swapchain, initialises audio and input, and renders ~190 frames through the Vulkan mapper (render passes, submits, presents, NvLL latency markers) before a crash inside its copy-protection code.

Fixed (all generic):
- **`EnumDisplaySettingsW` returned the DEVMODEA layout.** DEVMODEW has 64-byte name fields, so `dmBitsPerPel/PelsWidth/PelsHeight/DisplayFrequency` are at 168/172/176/184 (A: 104/108/112/120). The game found no valid display mode and fell back to uninitialised data. A and W now have separate layouts (`enum_display_settings`).
- **`SetRect`, `OffsetRect`, `InflateRect`, `IntersectRect` were no-op stubs** (the window size is computed with `SetRect` + `AdjustWindowRectEx`, so `CreateWindowEx` got garbage x/y/w/h). Implemented the whole user32 RECT family.
- `DISPLAYCONFIG_PATH_INFO.sourceInfo.modeInfoIdx` is now a plain index (0), not the packed `cloneGroupId=0xFFFF` form (the game indexes the mode array with it).
- `getaddrinfo`/`GetAddrInfoW`/`freeaddrinfo` (zero stubs reported success without writing `*result`); only NULL/localhost/dotted IPv4 resolve, the rest fail with WSAHOST_NOT_FOUND (offline by default).
- `SHGetSpecialFolderPathA/W` and CSIDL Program Files; `NtQueryInformationProcess` (basic info, debug port/object/flags look "not debugged"), `NtQueryVirtualMemory` (class 0 = VirtualQuery), `NtOpenProcess` (self), `NtQuerySystemInformation(SystemKernelDebuggerInformation)` no longer reports a kernel debugger, `GetNativeSystemInfo`, `Get/SetThreadGroupAffinity`, `SetDefaultDllDirectories`, `SetThreadStackGuarantee`, `Thread32First/Next` over `/proc/self/task`.
- API trace lines (`BEER_API_TRACE`) now carry the host thread id (`[API n tTID]`), the first SIGSEGV line prints its thread.

**Open: copy-protection (Arxan) crash after ~24 s / ~190 frames.** An obfuscated guard stub in the second `.text` (RVA 0x6033000+, e.g. 0x1470a411b `mov %rax,(%rcx)`) overwrites its caller's return address (slot at `rbp+8` of the calling frame) with `0x186d30a12`; the `ret` then jumps there (RIP=FA=0x186d30a12, thread != main). The value is identical in every run and with ASLR on or off, so it is a pure function of the image/environment, and it is exactly `0x146d30a12 + 0x40000000` (0x146d30a12 is a valid in-image address, so something contributes +0x40000000 too much; candidates: a Win32 constant or an API result that is 0x4000xxxx here, e.g. our fake export/trampoline addresses live at 0x40dc....). The routine is control-flow-flattened (`push rbp; lea rbp,[..]; xchg rbp,(rsp); ret` gadgets), so find the inputs dynamically: record with gdb (`record full` from a breakpoint just before the guard runs), or compare a run of the same exe under Wine. The stubs `UuidCreateSequential`, `GetSystemDefaultLocaleName`, `OpenProcessToken/AdjustTokenPrivileges`, `WinVerifyTrust`, `EventRegister`, `HeapSetInformation`, `SetHandleCount` are still zero-return stubs and are the first candidates (output buffers left uninitialised).

Handy: `tests/vulkan_guest` still passes after all of this; `make` can fail with "glslc: No such file" because something deletes the tracked `.spv` files (restore: `git restore -- renderer/vulkan/shaders/*.spv`).

## Session 5 addendum: why RDR2 shows "Social Club failed to load"

- The game never touches the registry or the Launcher pipe for this. Right before the dialog the game main thread calls
  `SHGetSpecialFolderPathA(CSIDL 0x26)` and then `GetFileAttributesW("C:\Program Files\Rockstar Games\Social Club\socialclub.dll")`
  (string table in RDR2.exe also holds `\Rockstar Games\`, `Social Club`, `Social Club Debug`, `\socialclub.dll`).
  The prefix's `Program Files` is empty, so the check fails (0xffffffff) and the game shows the error.
- The dialog itself says Accept opens Rockstar support and then quits, Cancel quits: with a missing Social Club both buttons end the game by design.
  So Enter -> quit is the game's intended behaviour, not an input bug.
- Fix needed: a real Social Club install in the prefix (`socialclub.dll` etc. under `drive_c/Program Files/Rockstar Games/Social Club`).
  The repack does not ship it (`_Redist` has only DirectX/VC++ redistributables).
- New diagnostics: `BEER_PIPE_DIAGNOSTICS=1` hex-dumps named-pipe traffic (the game never connects to `RDR2Launcher_Pipe`);
  control-socket `mem_regions`/`mem_read` can be used to search the live process for strings (ptrace/`/proc/pid/mem` are blocked by Yama).
- Note: heavy `BEER_API_TRACE` runs change timing; one traced run crashed after audio init, untraced runs did not.

### Session 5 addendum 2: Social Club present -> "Error code: 16"

- `ShellExecuteA/W/ExA/ExW` are real now (URLs/documents go to `xdg-open`; `.exe` returns SE_ERR_NOASSOC). Accept on the
  Social Club dialog opens the Rockstar support URL and then the game exits by design.
- Copying a real `Program Files/Rockstar Games/Social Club` (from another Proton prefix, `compatdata/3240220`) into the Beer prefix
  moves the dialog from "incomplete installation" to "Social Club failed to initialize. Error code: 16".
  `socialclub.dll` is still never mapped: right after the file check the game runs an Authenticode check:
  `WinVerifyTrust` (stub, returns 0) -> `WTHelperProvDataFromStateData(NULL)` (stub, NULL) -> `CryptQueryObject` (stub, fails).
  Next step: a real wintrust/crypt32 signer layer (state handle, `CRYPT_PROVIDER_DATA`/SGNR/CERT chain, cert store + `CertGetNameStringW`)
  built on libcrypto's PKCS7 parser over the PE security directory.

### Session 5 addendum 3: the crack's inline hooks never fired (root cause of the Social Club dialog)

- Reference run: `GE-Proton9-2` (`~/Desktop/GamesScripts/RDR2.sh`, which needs the full `Launcher.exe` path with `proton run`) reaches the RDR2
  main menu in ~35 s **without any Social Club install and without any dialog**. So the dialog was never about a missing Social Club.
- The Razor1911 module `1911.dll` (loaded by RDR2.exe) inline-hooks `LoadLibraryExA/W`, `GetFileAttributesW`, `CreateFileW/A` by patching
  5 bytes at the address `GetProcAddress(kernel32, name)` returns (it also suspends the other threads via Thread32*/OpenThread first).
  Beer gave every IAT slot its own thunk, so the address `GetProcAddress` returned (first thunk created for that name) was *not* the
  one the game's import table uses (`0x40005f88` vs `0x40001680` for GetFileAttributesW): the hooks were installed but no game call went through them.
  Fix: an import reuses the thunk an earlier import/GetProcAddress already created for the same function (`loader.c`, `guest_dll_resolve_imports`).
- With hooks live the Social Club dialog is gone. Also done: `GetProcAddress` by ordinal (previously crashed in `guest_dll_export`),
  `WinVerifyTrust` (missing file -> 2, existing -> 0, STATEACTION_CLOSE -> 0), `GetFileAttributes` error 3 for a missing parent directory.
- Reading the game's own code (`mem_read` over the control socket + objdump): the Social Club init function builds
  `<ProgramFiles>\Rockstar Games\Social Club\socialclub.dll`, `GetFileAttributesW`, then verifies the Authenticode signer
  (`WinVerifyTrust` + `WTHelperProvDataFromStateData` + cert name compare); error code 1 = not found, 16 = signature mismatch.
- Open: the game now stops at "ACTIVATION REQUIRED - Verifying game ownership failed and your offline activation data could not be loaded".
  The game connects to `RDR2Launcher_Pipe` and sends `<u32 13>"SCSI:26285943"`; the Beer-side Launcher just logs it (no reply is written; Wine behaves the same
  as far as the pipe goes). Next: compare what Wine does between the pipe write and the menu (hooked `CreateFileW` paths, `.1911\...\profile\Player`, `Software\Rockstar Games\InstallGUID`).
- Tools added: `BEER_CALLER_DIAGNOSTICS=<substr>` dumps the guest call chain when `GetFileAttributes*` is called with a matching path;
  `BEER_PIPE_DIAGNOSTICS=1`; failed `LoadLibrary*` calls are now logged.

### Session 5 addendum 4: matching Proton, what is now known about "ACTIVATION REQUIRED"

Reference behaviour (GE-Proton9-2, `~/Desktop/GamesScripts/RDR2.sh`, run with the full `Launcher.exe` path): menu in ~35 s, no dialog, no Social Club, no network traffic
besides `getaddrinfo(<hostname>)` -> 127.0.1.1. Launcher.exe stays alive polling `\\.\pipe\RDR2Launcher_Pipe`; the game sends `<u32 13>"SCSI:26285943"` (identical under Beer and Proton;
Launcher.exe only answers messages that start with `INIT:`, so no reply is expected).

Verified identical between Proton and Beer: `cfg.dat` (byte-identical, regenerated on demand), the hook installation order (first hooked `GetFileAttributesW` for the Social Club path
triggers 1911.dll's lazy patching of the game functions `0x142615114` signer check, `0x1426127cc`, `0x142616dc0`), the pipe handshake, the Social Club probes.

Fixed this session (all generic): shared thunk per imported function (inline hooks now fire), `GetProcAddress` by ordinal, `WinVerifyTrust`, `GetFileAttributes` error 3,
`GetFileVersionInfo*` error 2 for missing files, real name resolution in `getaddrinfo` (own hostname used to fail with WSAHOST_NOT_FOUND), `ShellExecute*`,
WMI (`platform/win32_wmi.inc`: Win32_Processor/Win32_VideoController rows, every other class an empty set, `IClientSecurity` blanket) and the Windows Firewall COM chain
(`HNetCfg.FwMgr` -> LocalPolicy -> CurrentProfile -> AuthorizedApplications -> Item) that used to fail with E_FAIL.

Still different (leads, in order of suspicion):
1. Proton's game process runs anti-debug/guard threads that call `NtQueryInformationProcess` classes 7, 0x1e, 0x1f, 0x1a, 0x0c, 0x00, 0x25, 0x2b, 0x03, 0x15 hundreds of times
   and one worker that wakes the main thread through `RtlWaitOnAddress`/`NtAlertThreadByThreadId` right before it opens `\\.\PhysicalDrive0..9` and
   `HKCU\Software\Rockstar Games\InstallGUID`. Under Beer only class 0x1e is ever queried (`BEER_NT_DIAGNOSTICS=1`), no PhysicalDrive access happens and `WaitOnAddress`/`WakeByAddress*` are
   not implemented. That worker (hardware/ownership check) never runs or never reports back, which would explain "offline activation data could not be loaded".
2. `GetFileInformationByHandleExW` / `SetFileInformationByHandleW` still resolve to NULL (Proton exports both).
3. Beer `OpenThread` rejects the host thread ids that `CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD)` hands out (1911.dll suspends threads while patching).
4. Missing NtQueryInformationProcess classes 3/0x0c/0x15/0x25/0x2b return STATUS_INVALID_INFO_CLASS.

New diagnostics: `BEER_CALLER_DIAGNOSTICS=<path substring>`, `BEER_PIPE_DIAGNOSTICS=1`, `BEER_NT_DIAGNOSTICS=1`, `BEER_SPIN_DIAGNOSTICS=1`, `BEER_HOOK_PROBE=1`, `BEER_PROCESS_DIAGNOSTICS=1`.
Note: the Launcher process shows up as comm `exe` (not `loader`), `pkill -x loader` only kills the game.

### Session 5 addendum 5: headless runs, in-process debugging tools, what the activation screen depends on

New run modes and tools (all generic):
- `BEER_HEADLESS=1`: no X/Wayland session needed. `xwayland_backend.c` answers every window call with a virtual 2560x1440 window, the Vulkan bridge
  creates `VK_EXT_headless_surface` surfaces and answers surface support/format/present-mode/capability queries itself, and `vulkan_map.c` provides a virtual swapchain
  (own images, round-robin acquire, present drains the guest semaphores) so overlay, effects and `screenshot` over the control socket keep working. The game runs to its legal
  screen and the activation screen without a desktop (used while the user's session was logged out).
- `BEER_BP=0xaddr,...` (+`BEER_BP_DELAY`): one-shot guest breakpoints (int3 written after the delay; first hit logs thread, argument registers and code-looking return addresses).
- `BEER_THREAD_DUMP_AT=<s>`: every thread prints its host and guest stack code addresses (`[TDUMP]`).
- Control socket `mem_read`/`mem_regions` is enough to dump the whole decrypted 121 MB RDR2.exe image (`rdr2_img.bin`), which can then be disassembled/searched with objdump.
- Real overlapped I/O for named pipes (`ReadFile` with OVERLAPPED stays pending, `GetOverlappedResult(Ex)`, `CancelIo(Ex)`); previously `GetOverlappedResult` was a zero-returning stub hit ~6700 times per run.

Static findings (1911.dll and the dumped game image):
- 1911.dll hooks three game functions through trampolines in a page at `0x13fff0000`: `0x142615114` (signer check) -> 1911 `0x18006f5f0`,
  `0x1426127cc` -> `0x18006f110`, `0x142616dc0` -> `0x18006f1a0`. The last two are in the game's crypto module (PBKDF2-style: 2000 iterations, 16-byte salt, 32-byte key) -
  the key derivation/decryption of the offline activation data. `0x18006f1a0` -> `0x18006b830` -> `0x180015ae0` -> `0x180014230` -> `0x180015620`, which runs
  `whoami.exe`/`hostname.exe` through `CreatePipe` + `CreateProcessA` (machine/user fingerprint) - the process Proton shows the game spawning.
- Under Beer none of those hooks is ever entered (breakpoints on `0x18006f110/1a0/5f0`, `0x180015ae0/15620/14230` never hit in 100 s), so the fingerprint/activation provisioning never runs.
  Which game code calls `0x1426127cc` (vtable slot 4 of the class constructed at `0x1426116dd`, vtable `0x14361f2a0`) / `0x142616dc0` (no static caller) is the open question.
- `1911.dll` also needs `GetFileSecurityW`, `AccessCheck`, `DuplicateToken`, `MapGenericMask`, `CreatePipe`, `SetHandleInformation`, `CreateTimerQueueTimer`,
  `DeleteTimerQueueTimer` - none of them is implemented in Beer yet (they would be zero-returning stubs when reached).
- The game's `Settings\*_<profileid>.bin` files are plain XML UI settings, not activation data; `cfg.dat` is identical in both prefixes.

### Session 5 addendum 6: breakpoints with expected byte, SC manager flow

- `BEER_BP` entries can carry the expected first byte (`0xaddr:48`); the breakpoint thread retries for 3 minutes and arms only when the (Arxan-decrypted) byte matches, so it survives lazy code decryption.
- Game SC manager: `0x1427c8a5c` (init) -> `0x1427cd5c8` (find/load socialclub.dll) ; failures are recorded with `0x1427f7dc4(obj, code)` (codes 5, 0xb, 0x12, 0x13, 0x14, 0x10, 1).
  In the current Beer flow `0x1427cd5da` is hit (caller `0x1427c8a7d`) but the error setter is never called, so the "ACTIVATION REQUIRED" screen does not come from the Social Club manager.
- `activationDataThing` (RDR2.exe string at `0x143421700`) is just a field name in the save-game structure, not the ownership check.
- Next step: find the code that shows the screen's text key (GXT key not present in process memory as text) by breakpointing UI/message-box creation entry points, or compare the thread
  list of a Proton run (the guest worker that runs `whoami`/`hostname` and wakes the main thread through `NtAlertThreadByThreadId`) with `BEER_THREAD_DUMP_AT` output.

### Session 5 addendum 7: security/pipe/timer APIs, title.rgl

- Implemented (platform/win32_advapi_misc.inc): `DuplicateToken(Ex)`, `GetFileSecurityW/A` (empty self-relative descriptor), `AccessCheck` (always granted), `MapGenericMask`,
  `CreatePipe` (host pipe wrapped in file handles; `ReadFile` reports ERROR_BROKEN_PIPE at EOF), `SetHandleInformation`, `CreateTimerQueue(Timer)`/`DeleteTimerQueue(Timer|Ex)`
  (host thread with its own TEB that calls the guest callback). `CreateProcess` answers `whoami.exe`/`hostname.exe` in-process (output goes to the redirected stdout handle), since there is no Windows system dir.
- Result: with all of this in place the crack's hooks (`0x18006f5f0/110/1a0`) and the whoami path (`0x180015620/15ae0/14230`) are still never entered (breakpoints, 75 s), the screen is unchanged.
  So the divergence is earlier than anything these APIs affect.
- `title.rgl` (RGLM header, 2000 bytes) and `index.bin` are not opened by the game under Proton either (traced 70 s); they are not part of this check.
- Proton prefix registry has no Rockstar keys; nothing to copy from compatdata (cfg.dat, Player, ProfileSettings and the Settings XML files were all tried, see addenda 3 and 5).

### Session 5 addendum 8: Win32 file mappings, Wine relay findings

- `CreateFileMappingA/W`, `OpenFileMappingA/W`, `MapViewOfFile(Ex)`, `UnmapViewOfFile` are real now (they were silent zero stubs), built on the NT section module;
  named page-file mappings live in `/dev/shm/beer-map-<name>` so separate Beer processes share them (`BEER_NT_SECTION_DIAGNOSTICS=1` logs them). RDR2/1911.dll do not use them in this phase.
- Wine relay tracing (registry `HKCU\Software\Wine\Debug` "RelayInclude" works in GE-Proton9-2; "RelayFromInclude" does not) shows 1911.dll's
  inline hooks in action under Proton: every game `CreateFileW` goes through the hook, which compares the name against "cfg.dat"; the game then creates
  `DxDiagProvider` (dxdiagn.dll) and `WbemLocator` and reads `Software\Wine\VR`. With relay enabled the game terminates itself shortly after (`TerminateProcess(-1,0)`
  from 0x140136b29), so relay cannot follow the activation phase.
- Proton cannot run the game without a desktop session (no DISPLAY -> crash into winedbg within 20 s), so Proton comparisons need the user logged in.

### Session 5 addendum 9 – hooks verified live, exe thread-attach TLS
- `BEER_BP` now accepts `module.dll+0xoff[:byte]` (resolved once the DLL is mapped) and restores bytes through /proc/self/mem (the old direct write faulted on read-only DLL text, which made earlier "hook never entered" conclusions WRONG). With the fix: 1911's inline hooks (LoadLibraryExW/A, CreateFileW/A, GetFileAttributesW) ARE entered in Beer, via thunk -> detour page 0x3fff0f.. -> 1911 hook fn.
- `BEER_THUNK_NAMES=1` prints thunk index/address/name.
- New: the executable's own TLS callbacks now get DLL_THREAD_ATTACH/DETACH on new threads (Windows does; Arxan's per-thread anti-debug runs there). Only NtQueryInformationProcess class 0x1e is seen per thread (Proton also does 7 and 0x1f); `BEER_NO_EXE_THREAD_TLS=1` disables.
- Still open: 1911's `_beginthreadex` site (1911.dll+0x5ea1d) never runs in Beer; ACTIVATION REQUIRED persists. Proton's startup threads (net poll / DXVK display query / cfg.dat+whoami) are not reproduced.

### Session 5 addendum 10 – ACTIVATION REQUIRED fixed (game reaches Brightness Calibration)
Root cause: RAGE reads the crack's offline activation (`%APPDATA%\.1911\Red Dead Redemption 2\profile\cfg.dat`) through
its own hook-proof file path: function 0x1425b7da4 validates the PEB (BeingDebugged == 0, **PEB->Ldr->Length == 0x58**),
walks `InLoadOrderModuleList` hashing lowercased BaseDllName (FNV-1a 64) to find ntdll/kernel32/**kernelbase**, parses
their export tables by name hash, then calls LdrLockLoaderLock / RtlGetNtVersionNumbers / RtlInitUnicodeString /
NtCreateFile / NtReadFile directly (Proton relay: `NtCreateFile(... cfg.dat) ret=1424eb30d`). In Beer the check returned
2 (Ldr Length was 0x40), then 8 (RtlGetNtVersionNumbers not exported) → cfg.dat never read → activation dialog.
Found with: `BEER_CALLER_MATCH` call chains, `BEER_BP` with fast polling (`BEER_BP_POLL_US`, code is decrypted only while
it runs), Wine `RelayInclude` on ntdll functions, and a hash scan of the decrypted RDR2 image against every Proton
system-DLL export (lists all by-hash imports: GetSystemFirmwareTable, LdrGetDllHandle, LdrGetProcedureAddress,
LdrLock/UnlockLoaderLock, NtClose, NtCreateFile, NtQueryInformationProcess, NtQuerySystemInformation,
NtQueryVirtualMemory, NtReadFile, RtlAnsiStringToUnicodeString, RtlGetNtVersionNumbers, RtlInitUnicodeString).
Generic fixes:
- PEB_LDR_DATA is the real 0x58 bytes (Length 0x58); LDR entries padded to the Win10 size with Flags/LoadCount/HashLinks/TimeDateStamp; KERNELBASE.dll entry added (same fake image as kernel32).
- New exports: RtlGetNtVersionNumbers, LdrLockLoaderLock/LdrUnlockLoaderLock, RtlAnsiStringToUnicodeString, GetSystemFirmwareTable/EnumSystemFirmwareTables (SMBIOS from /sys/class/dmi/id).
- RtlLookupFunctionEntry searches every guest DLL's .pdata, not only the EXE's.
- ntdll Nt*/Zw* fake exports now begin like Windows syscall stubs (`mov r10,rcx; mov eax,ssn`); guest `syscall` with those numbers is emulated through a seccomp SIGSYS trap (Proton has the same for RDR2). Every guest thread gets a signal stack.
- Diagnostics: BEER_HWBP (needs perf_event_paranoid<=2), BEER_CALLER_MATCH, BEER_CHAIN_DEPTH, BEER_SYSCALL_DIAGNOSTICS.

### Session 5 addendum 11 – keyboard input in RDR2 (first-run setup screens now navigable)
- RAGE polls its DirectInput keyboard (`GetDeviceState`, like Proton: ~5700 calls) only while its own "window active"
  flag is set, and that flag is driven by WM_ACTIVATEAPP/WM_ACTIVATE. Beer never sent the activation burst: RAGE calls
  SetFocus on the hidden window (sets `g_window_focused`, WM_SETFOCUS only), the native fullscreen window is already
  mapped, and both ShowWindow and X FOCUS_IN gated the burst on "not focused"/"was hidden". New `g_window_activated`
  tracks activation separately; ShowWindow/FOCUS_IN deliver WM_ACTIVATEAPP/WM_NCACTIVATE/WM_ACTIVATE once per activation.
- Raw input: unknown HID usages in RegisterRawInputDevices are accepted (no longer fail the whole array).
- Control socket `key` command (`{"cmd":"key","vk":13,"dik":28,"down":1}`) injects a key exactly like a real X event
  (GNOME/mutter does not deliver xdotool XTest keys to Xwayland clients). Diagnostics: BEER_WNDPROC_DIAGNOSTICS,
  DirectInput Acquire caller/refusal logging.

### Session 5 addendum 12 – RDR2 reaches story mode
On the desktop (DISPLAY=:0) with key injection, RDR2 now goes: legal screens → Brightness/Subtitles/Audio first-run
setup → tintype loading screens → opening story cutscene (Colter, Dutch/Hosea/Arthur, opening credits); ~6 minutes with
no errors. Open issue: in headless mode (BEER_HEADLESS=1, virtual swapchain) the game stops with ERR_GFX_STATE right
after the intro Bink videos close, i.e. when the 3D renderer starts using the swapchain; desktop runs are unaffected.

### Addendum 13 — RDR2 intermittent start-up crash (2026-10-28)

- A user launch crashed at RIP `0x1426c0d92` reading `[NULL+0x20]` right after `[VKMAP] swapchain ...`: RAGE's
  buffer factory (`0x14269e2f8` → device vtable `+0x110` = `0x1426980f0` → `0x142670570`) returned false and the
  caller dereferences the result unchecked. That routine fails on any non-zero result of vkCreateBuffer,
  vkBindBufferMemory, vkMapMemory and friends, or of its own suballocator.
- Not reproduced in 23 desktop launches (file output, and pty output drained at terminal speed). GPU memory was ample.
- The Vulkan bridge now logs `[VKERR] <command> -> <VkResult>` for every failing create/allocate/bind/map/submit/wait
  command (thread-local current thunk, checked after the host call; costs nothing on success). Normal RDR2 runs show
  one late `vkAllocateMemory -> -2` and `vkAllocateDescriptorSets -> VK_ERROR_OUT_OF_POOL_MEMORY`, both handled by
  the game.
- Separately, 1 of 23 launches hung inside RDR2.exe's Arxan start-up (log stops after `[ENTRY] Before TLS/entry
  handoff`). Not yet investigated.
- **Root cause found** (same day): the crash is deterministic when the loader is started from a desktop terminal
  (Alacritty under GNOME) whose soft `RLIMIT_NOFILE` is 1024. NVIDIA backs each `vkAllocateMemory` with file
  descriptors, RDR2 exceeds 1024 during start-up, the driver returns `VK_ERROR_OUT_OF_DEVICE_MEMORY` (20 `[VKERR]`
  lines in the failing log), the buffer factory fails and the game dereferences NULL. My test shells inherited
  524288 from VS Code, which is why it never reproduced. `main` now raises the soft file limit to the hard limit
  (as Wine does); verified with `ulimit -Sn 1024`.

### Addendum 14 — RDR2 performance and memory (2026-10-28)

Measured with the built-in sampler (`BEER_PROF_SAMPLE=1`; each SIGUSR2 now dumps `/tmp/beer-prof.txt` and starts
a new interval) and the control socket's `status` (keep one connection open: fps/cpu are deltas per connection).

- **getenv was ~23% of all CPU.** Diagnostic `getenv("BEER_...")` checks sit on hot paths (Sleep, HeapAlloc,
  QueryPerformanceCounter...), and glibc's getenv scans the environment with strncmp each time. `platform/beer_env.h`
  is force-included into every loader object: literal names are cached per call site (one load), other BEER_* names
  in a lock-free table, non-BEER names still go to libc (the loader setenv()s APPDATA etc.). Main-menu CPU halved.
- **glibc arenas kept ~400 MB of freed memory** (92 threads, dozens of 64 MB arenas). A background `malloc_trim`
  every 20 s (`BEER_NO_MALLOC_TRIM`, `BEER_MALLOC_TRIM_S`) keeps RDR2 at ~5.6 GB instead of growing past 6 GB;
  the control socket has a `trim` command. VirtualAlloc was checked: commits are lazy, decommit uses MADV_DONTNEED.
- `Sleep(0)` now yields like Windows.
- Gameplay (prologue ride, Ultra preset at 2560x1440 on an RTX 2070 SUPER): 33–36 fps with the GPU at 98%, i.e.
  GPU-bound at those settings. RDR2 compiles pipelines on its own background thread (libnvidia-gpucomp); that is
  not on the frame path. The user's 5 fps coincided with RAM exhausted (15 GB total, swap full, game ~6 GB) and Ultra
  textures near the 8 GB VRAM limit.
- Still open: a ~60 s stretch after "Story" with no presents (fps 0, CPU flat at 1.5 cores) while the world loads;
  the loader is still built at -O0 with SIMD disabled.

### Addendum 15 — RDR2 audio: separate streams, WASAPI clock follows the sound server (2026-10-29)

RDR2 plays its game audio through WASAPI (shared mode, 48 kHz stereo S16, asks for a 10 ms buffer) and Bink videos
through DirectSound. Problems found:

- **One Pulse stream for everything.** WASAPI and every DirectSound buffer appended into the same pa_simple stream,
  so during videos game and video PCM were concatenated (twice real-time: the queue grew, the game's audio thread
  blocked), and a DirectSound Stop (BinkClose) flushed the game's audio too. `audio_backend` now has
  `BeerAudioStream` objects: one per WASAPI client, one per DirectSound buffer (opened on Play, closed on the last
  Release), plus the default stream for waveOut. PipeWire mixes them.
- **WASAPI position was wall-clock time.** padding = submitted - position kept the game only one buffer ahead of real
  time, so the server held almost nothing and PipeWire (~21 ms quanta) found it empty on nearly every cycle:
  36,541 underruns in ~3.5 min with `BEER_AUDIO_DIAGNOSTICS=1`. The position now follows the server
  (`beer_audio_stream_bytes_heard` = handed over - pa_simple_get_latency) plus a 40 ms margin
  (`BEER_AUDIO_LATENCY_MS`): the server holds ~55–60 ms, drift-free against the sound card. Shared-mode buffers are
  at least 30 ms (three periods, as Wine's drivers do). Same run afterwards: 54 underruns, all in one burst while
  the game initialised, none through videos, menu, loading and the opening cutscene.

### Addendum 16 — loading stalls: Bink decoded on the caller (2026-10-29)

- RDR2's intro cards ("Even the west had mostly been tamed") are Bink videos played while the world loads; they ran
  at ~1 fps (CPU 1.5 cores, GPU 5%, almost no disk wait). Beer had replaced BinkDoFrameAsyncMulti/Wait and
  BinkStartAsyncThread with a synchronous BinkDoFrame on the caller (added for Sekiro/RE8 when Bink's workers spun),
  so whole-frame decodes ran on the game's movie/render path. With Bink's native workers the loading phase runs at
  40–60 fps. The synchronous path remains behind `BEER_BINK_SYNC=1`.
- Stub calls log their first 16 calls and then powers of two (`BEER_STUB_LOG_ALL=1` for all): RDR2 called
  ResetWriteWatch ~1300 times a second, an unbuffered stderr write each (logs shrank from >100 MB to ~1 MB).
- Control-socket `status` reports `max_frame_ms` and `hitches` (presents >50 ms apart) since the previous request.
  Loading + opening cutscene: 0 hitches, worst frame 36 ms.
- Seen once since (8 min in, opening cutscene): SIGSEGV reading NULL at img+0x2ea0e89, not yet analysed.

### Addendum 17 — object scanner (2026-10-30)

`platform/beer_objects.c` (control commands `obj_*`, see `beer_objects.h`) and the manager's **Objects…** window
(`manager/objects_window.py`, maths in `manager/transforms.py`):

- Finds transforms in writable anonymous memory: 4x4 / 3x4 / transposed float matrices (orthogonal, right-handed
  rows of equal-ish length) and float/double quaternion+translation+scale. Each transform's holder is the nearest
  earlier pointer to a vtable in a guest module; objects pointing at a holder become entities (RAGE keeps matrices in
  small fwTransform-like holders). Groups = (vtable, offsets, layout); MSVC RTTI names when present (RDR2 has none).
  RDR2 gameplay: ~260k transforms, ~10k groups, 14 GB read in ~24 s.
- `obj_find_player` injects W then S: the controlled character is what moved forward and back. Verified in RDR2
  (Arthur found; several copies at his position). `obj_near` lists objects around a point.
- Writing the matrix alone does nothing in RDR2: the game rebuilds it every frame from the physics state.
  `obj_copies` finds every float/double triple equal to a position and `obj_shift` moves them all, re-writing for
  hold_ms. Not yet tested in game, and the window's position edits do not use them yet.

- Mouse clicks falling through the game window (2026-10-28): first blamed on gdb, but it also happens in plain runs started from a terminal (intermittent; in one failing Sekiro run Beer received no ButtonPress at all while key and motion events arrived; in an RE8 run XI2 showed the presses delivered to the game window). Cause still unknown; next step is `xwininfo -all`/`xprop` on the live window while it fails. Beer re-grabs the pointer right after FocusOut when the cursor is hidden (`apply_pointer_confine_locked`), worth checking.
- Camera snapping (2026-10-28): XWayland has an absolute slave pointer (`xwayland-pointer`, valuators absolute, also reports every XWarpPointer) next to `xwayland-relative-pointer`. Beer's XI2 raw motion (selected for all master devices) added the absolute device's screen coordinates as deltas, so each `SetCursorPos(1280,720)` re-centre turned into a ~screen-sized camera jump. Raw motion from sources whose X/Y valuators are absolute is now ignored (`xi_source_is_absolute_locked`, per-source cache via XIQueryDevice).
- Input fixes (2026-10-28): X11 detectable auto-repeat (held keys no longer arrive as release/press pairs; repeats are WM_KEYDOWN with bit 30 and no DirectInput event); every DirectInput mouse device gets all motion since its own last poll (Sekiro opens 4 mice and 4 keyboards; previously the first poller took everything) and starts from zero at Acquire; DIPROP_AXISMODE honoured (Sekiro uses relative); QueryPerformanceFrequency is 10 MHz like Windows (was 1 GHz).
- Character turns on the spot but does not walk (2026-10-28): input confirmed correct (W held, direction changes turn him). Not uncapped fps: BD11 shows ~28 fps with sync=1, dips to 9-10. Cause unknown; suspect animation root motion / physics.
- Pop-in fix (2026-10-28, verified in RE8; in Sekiro it helped but the main cause was the occlusion-query count below): pre-rasterisation SPIR-V (vertex, tess-eval, geometry) now decorates its BuiltIn Position output `Invariant` (`spirv_invariant_position` in d3d12_shader_translator.c, both DXBC and DXIL paths; `BEER_SPV_INVARIANT_POSITION=0` disables). D3D gives bit-identical positions for identical math across different shaders; Vulkan only for Invariant outputs, otherwise FMA contraction can differ per shader and coplanar depth tests (occlusion proxies, depth-equal passes) flicker. DXVK does the same by default. Validated: all 532 Sekiro title-screen modules pass spirv-val (NDK shader-tools), all 87 vertex shaders decorated.
- FIXED (user verified "perfect", 2026-10-28): Sekiro random pop-in/pop-out on every camera move. Sekiro reads D3D11 occlusion queries every frame (~3800 GetData in 1440 frames) and compares the sample count against a threshold; BD11 answered every occlusion query with 1 sample (= "barely visible"). `ctx_get_data` now reports 16M samples (`BEER_BD11_OCCLUSION_SAMPLES=<n>`); real Vulkan occlusion queries for BD11 would restore the culling benefit. Not the RE8 cause: BD12 already uses real VkQueryPool occlusion queries. Also done: BD11 DrawIndexedInstancedIndirect / DrawInstancedIndirect / DispatchIndirect (Sekiro uses none: indirect=0), one-time warnings for CopyStructureCount / SOSetTargets / DrawAuto (all previously silent no-ops), `[BD11 QUERIES]` per-type counts with BEER_BD11_STATS=1. Tessellated draws are still skipped (3-6% of draws).
- RE8 occlusion-proxy pop-in ROOT CAUSE FIXED (user verified with the workaround off, 2026-10-28): it was missing position invariance (see the Invariant entry above). The BD12 proxy workaround (`BEER_BD12_PROXY_ALWAYS`, `BEER_BD12_PROXY_BIAS` in bd12_graphics.c) was removed, so RE8 has its GPU occlusion culling back.
- TODO (user, 2026-10-28): Sekiro shows the same object pop-in/culling artefact as RE8. Fix in both, possibly one shared bug: RE8 was GPU occlusion culling by proxy draws whose depth compare differs from D3D hardware (worked around with BEER_BD12_PROXY_ALWAYS, real cause open: depth bias/precision/MSAA depth/VS invariance). Sekiro is D3D11 (BD11 on BD12): check its occlusion queries/predication and depth-only proxy draws first.
- Player actions dead (2026-10-28) — FIXED (user verified). Walk/jump/attack/prosthetic did nothing while idle animation and turning worked. Cause: Beer's locale string APIs, from which Sekiro's statically linked CRT builds its ctype/case tables: `GetStringTypeW` ignored the info type and reported lowercase letters as UPPER|ALPHA (no C1_LOWER; uppercase lacked C1_ALPHA; no C1_XDIGIT), so `toupper('a')` stayed 'a'; `CompareStringW/A` ignored NORM_IGNORECASE; `LCMapStringA` always failed; `LCMapStringW` ignored LCMAP_SORTKEY. Rewritten to Windows semantics (CT_CTYPE1/2/3, Latin-1 + C.UTF-8 case mapping, ignore-case/ignore-symbols compare, sort keys, A variants via the W ones). Ruled out on the way: missing imports (none called), file I/O (all reads complete), waits (no timeouts), Oodle shim, input path, fps.
- `BEER_STEAM_ID=<SteamID64>` overrides Beer's fixed offline SteamID so saves from another account (e.g. a Proton save under the repack's ID 76561197960267366) load.
- Sekiro gameplay runs at ~10 fps: profile (`BEER_PROF_SAMPLE=wait`, SIGUSR2 starts/stops, /tmp/beer-prof.txt) shows the BD11 deferred-Map lazy scratch (mmap/munmap/mprotect per Map, SIGSEGV per touched page, page diffs at Unmap) dominating worker threads and the main thread waiting on the GPU (NVIDIA ioctl). Fix by renaming DISCARD maps into persistent mapped rings instead of scratch + diff.
- New diagnostics: `BEER_BD11_FPS=1` (fps, game sync interval, worst frame per second); with `BEER_INPUT_DIAGNOSTICS=1`: `[MOUSE 1s]` per-second DirectInput/cursor summary, per-device mouse values, held keyboard bytes, native focus in/out, raw-motion source classification.
- Build fix (2026-10-28): the `beer_call_consolidate_asm` top-level asm switched to `.text` without restoring the section, so the following `__thread` variables were emitted outside `.tbss` (`Accessing ... as thread-local object`); it now uses `.pushsection .text` / `.popsection`.
- `libvkd3d-shader.so.1` (BD12 DXBC VS translation) was found only through hard-coded, versioned Steam runtime paths that a runtime update removed ("VS translation failed ... set BEER_VKD3D_SHADER_LIBRARY", every BD11 pipeline failed). `d3d12_shader_translator.c` now globs `SteamLinuxRuntime_*/*_platform_*` and umu `steamrt*/steamrt*_platform_*` for `x86_64-linux-gnu/libvkd3d-shader.so.1*` (newest first) after the override and system names.
- Still open in the 3D world: tessellation draws skipped; vkd3d logs `convert_descriptor_info Invalid resource data type 0xf for API version 0x2` repeatedly.

### 32-bit (PE32) executables are not supported; Ghost of Tsushima launcher path (2026-10-27)
The loader accepts only PE32+ images (`Not PE32+ (64-bit); magic=0x010b` for anything else). `EOSAuthLauncher.exe` in the GoT folder (and `NoDVD/Online Fix/EOSAuthLauncher.exe`) is PE32 (magic 0x10b, 274 KB), so it cannot be started with `./loader`; `GhostOfTsushima.exe` is PE32+. The launcher only reads `OnlineFixEOSAuthLauncher.ini` (`Exe=GhostOfTsushima.exe -AUTH_LOGIN=... -epicapp=... -epicuserid=%userid% ...`) and spawns the game with those arguments. Two gaps follow: (1) no PE32/WOW64 support (a 32-bit loader path: 32-bit address space, x86 thunks, a 32-bit kernel32/user32 surface, far larger than any single fix), and (2) the loader never passes guest command-line arguments: `loader.c` rejects any `-` option (`Unknown option`) and `GetCommandLineA/W` return only the exe path, and `CreateProcess*` of a second image is not a launcher path either. Cheapest route to a launcher-equivalent run is (2): forward everything after the exe (or after `--`) to the guest command line, then start `GhostOfTsushima.exe` directly with the ini's arguments (the game's EOS/Online-Fix DLLs are in its own folder). Not done yet.

### Ghost of Tsushima: GPU/driver checks passed (2026-10-27)
- `nvapi_QueryInterface` (NVAPI shim in `loader.c`, before `impl_GetProcAddress`): returns function pointers only for ids it implements (Initialize, Unload, GetErrorMessage, GetInterfaceVersionString, EnumPhysicalGPUs, GPU_GetFullName, GPU_GetPCIIdentifiers, SYS_GetDriverAndBranchVersion), answered from `beer_vulkan_host_gpu_info` and only when the host GPU is NVIDIA; unknown ids log `[NVAPI] QueryInterface(0x...) -> NULL` like the real library. `BEER_NVAPI_DIAGNOSTICS=1` logs served calls. GoT queries 0xAD298D3F, 0x33C7358C, 0x593E8644, 0x348FF8E1, 0x35C29134, 0xD995937E, 0x34EF9506, 0x1E9D8A31, 0xAEF96CA1 which are not provided yet (names not identified); its "No installed graphics card" box still appears once (before the SM check), the game then continues.
- `D3D12SerializeRootSignature` (unversioned, v1.0 desc) added in `graphics/d3d12/d3d12_api.c` on top of the versioned serializer; GoT reached it through `sl.interposer.dll` and used the NULL blob (null-deref crash loop at RVA 0xe78096 is gone).
- `IDXGIAdapter::CheckInterfaceSupport` (vtable slot 9) now reports UMD 32.0.15.7200.
- BD12 `CheckFeatureSupport(OPTIONS)` was zeroed by an early return that shadowed the `BEER_DXR_FEATURES` block, so "GPU is not supported" could not be avoided; the early return is now skipped when `BEER_DXR_FEATURES` is set (default behaviour unchanged).
- With `BEER_DXR_PROBE=1 BEER_DXR_FEATURES=1 BEER_DXR_PROBE_SM=66`: no GPU-unsupported box; the only remaining box is "newer drivers (>= 552.44) ... current driver (version )" i.e. the driver version string is empty (source not CheckInterfaceSupport; likely NVAPI or registry, unidentified). The game then loads FSR3/XeSS/DLSS DLLs (`ffxGetInterfaceDX12`, `xessD3D12CreateContext` are stubs returning 0), stubs `CreateFontW`/`LoadBitmapW` return 0, and the game calls `ExitProcess(1)` from RVA 0x4bde62 (cause not yet found). One earlier run crashed in host libc (null) during startup before DXGI; two reruns did not reproduce it. RE8 45 s gate: no fatal/device loss, but the log shows heavy `[BD12 DROP]` counts (PSO compile failed) that were not compared against a baseline.
Logs: scratchpad got5/got6/got7_*.log. Next: identify the NVAPI ids (hand-derived from the game's own call sites, not copied export tables), find the driver-version source, then the `ExitProcess(1)` reason (likely after the failed font/bitmap creation or a failed FFX/XeSS/DLSS init).

### Ghost of Tsushima: why it exits, guest command line (2026-10-27)
- Guest command line: the loader now forwards everything after the executable to the guest (`GetCommandLineA/W`, PEB `ProcessParameters->CommandLine`, `CommandLineToArgvW`), formatted `"<exe>" arg1 ...` with Windows quoting; with no extra arguments nothing changes (still the bare path). Verified: GoT's `ExitProcess` stack shows argc 11 with the ini arguments. This is the launcher-equivalent for `OnlineFixEOSAuthLauncher.ini` (`./loader ... GhostOfTsushima.exe -AUTH_LOGIN=... -epicapp=...`), but it did not change the outcome below.
- Root cause of `ExitProcess(1)` (found with gdb: hardware breakpoints on guest RVAs work because guest code runs natively; a gdb Python script can arm software breakpoints on every `call` of a function once the image is mapped): main init (`0x1404bbc80`) -> `NxApp` virtual init (`0x140421f80`) runs the game's OWN launcher window (`0x140452680`: init `0x140451400` then a `PeekMessage` loop until the launcher state is "continue"=2; the game logs `NxApp: Launcher state is not continue` and exits with state 3 when init fails). The launcher init fails because Beer has no GDI at all: `LoadBitmapW(0x69)` returns 0 and the following `GetObjectW(bitmap,0x20,&BITMAP)` must be nonzero; `CreateFontW` also returns 0 (all from the generated stubs in `win32_missing_exports_table.inc`). No `CreateCompatibleDC/CreateDIBSection/SelectObject/BitBlt/StretchBlt/TextOutW/DrawTextW/GetObjectW/LoadBitmapW/CreateFontW` implementations exist anywhere in loader.c.
- Needed next (smallest useful GDI): GDI object table (HBITMAP/HDC/HFONT/HBRUSH/HPEN), `LoadBitmapW` from the PE's RT_BITMAP resources, `GetObjectW`, `CreateFontW` (+ `GetDeviceCaps`, `MulDiv` already used), memory DCs with `CreateCompatibleDC/Bitmap/DIBSection`, `SelectObject`, `BitBlt/StretchBlt/StretchDIBits/SetDIBitsToDevice` onto the window DC via the existing RGBA presenter (`xwayland_window_present_rgba8`), text via a bitmap font (overlay font data exists). The launcher window then needs mouse hit-testing to reach "Play" (the game handles WM_LBUTTON itself). RE8 30 s smoke after the argument-parsing change: no fatal/device loss.

### Software GDI + PE resources (2026-10-27)
New `platform/win32_gdi.{c,h}` and `platform/win32_resource.{c,h}` (wired into `PLATFORM_SRCS`, registered in `g_impls`; the generated stubs for every name implemented were removed from `win32_missing_exports*.inc`, because the first match in the table wins).
- Resources: `FindResourceW/A/ExW/ExA`, `LoadResource`, `LockResource`, `SizeofResource`, `FreeResource` walk the mapped PE resource directory (reads go through `process_vm_readv`, so synthetic module handles fail cleanly). `beer_resource_set_default_module` is set after the exe is mapped (NULL hmodule).
- GDI: object table (bitmap/font/brush/pen, stock objects 0-19), memory DCs, window DC = `FAKE_HDC`, 32bpp top-down surfaces, DIB sections (24/32bpp, real `ppvBits`), `LoadBitmapW/A` + `LoadImageW/A` (IMAGE_BITMAP from resources, DIBs 1/4/8/16/24/32bpp, no RLE), `GetObjectW`, `CreateFontW/A/IndirectW`, `CreateSolidBrush/Pen`, `SelectObject`, `BitBlt/StretchBlt/PatBlt` (common ROPs), `StretchDIBits/SetDIBitsToDevice`, `AlphaBlend/TransparentBlt`, `TextOut*/ExtTextOutW/DrawText*/GetTextExtent*/GetTextMetricsW` (monospace bitmap glyphs from `overlay_font.h`, nearest of 3 sizes, ASCII only), `FillRect`, `Rectangle`, `Get/SetPixel`, `GetDeviceCaps` (96 dpi, desktop size), `GdiFlush`. Drawing on the window DC marks it dirty and `ReleaseDC`/`EndPaint`/`GdiFlush` convert BGRA->RGBA and present through `xwayland_window_present_rgba8`; nothing is presented unless GDI actually drew.
- Not done: clipping regions, `SetViewportOrg`/mapping modes, paths, `GetDIBits`/`SetDIBits`/`CreateDIBitmap`, palettes, real font rasterisation (proportional/TrueType, non-ASCII), multiple native windows (the backend still has one window), `SaveDC/RestoreDC` are no-ops.
- Ghost of Tsushima: its own launcher window (790x445, Play/Options/Quit, artwork) now renders correctly (screenshot taken with `xwd -name <title>` and converted with PIL; `xwd -root` fails under XWayland). Clicking Play delivered WM_LBUTTON at the right client coordinates in one run and the game left the launcher and continued init (Vulkan/DXGI re-init, NVAPI queries 0xAEF96CA1 / 0xAC1CA9E0 not provided); a second run was not conclusive (no input diagnostics). Next: run it by hand with `BEER_INPUT_DIAGNOSTICS=1`, click Play, and follow the post-launcher init.

### Ghost of Tsushima after the launcher (2026-10-27, continued)
- Launcher: renders and accepts Play (mouse or Enter). Clicks passed through the window only on runs started under gdb (both gdb runs); plain launches, including `--presenter=x11` and the default Vulkan presenter, received them. Use keyboard when running under gdb.
- After Play the game destroys the launcher, creates its render/worker threads and a 2560x1440 game window (seen once, in a slowed API-trace run) and then crashed in `ID3D12CommandQueue::Signal` with a NULL fence (`queue_signal` in `bd12_com.c`; now returns `E_INVALIDARG` and logs `[BD12] ID3D12CommandQueue::Signal(... null argument)`; `CreateFence` logs an unsupported IID instead of failing silently).
- Without tracing the game usually idles after Play with no window. Cause found: worker thread (guest entry `0x1404235a0`, created by `_beginthreadex` from the NxApp init at `0x1404227f9`) copies a 0x30-byte argument block from the creator's stack (event handles `e000000d`/`e000000e`), calls `0x14040a940`, which raises `RaiseException(0x406D1388)` (SetThreadName idiom), then waits `INFINITE` on the first handle and exits the thread if the wait returns non-zero. In failing runs that wait is issued on garbage (`0x40a95d00000001`), the loader returns WAIT_FAILED for the unknown handle and the thread ends, so the creator waits forever on `e000000e`. The argument block in memory is intact at that point (`BEER_THREAD_DIAGNOSTICS=1` dumps it at create, start and failure), so a callee-saved register (rbx or r12) is corrupted inside the thread's prologue. Skipping the 0x406D1388 dispatch (`BEER_SKIP_THREADNAME_EXCEPTION=1`) got one run past it (then a SIGILL later); restoring rbx/rbp/rsi/rdi/r12-r15 from the captured CONTEXT on `RaiseException` return (kept: asm entry + `beer_raise_regs_clobbered` flag) did not fix it, and the thread runs fine in other runs, so the failure is intermittent and may be a thread-startup race (two threads, ids 10 and 11, start within microseconds) rather than the exception path. The unwinder reports `entry=0x14352862c handler=0x0` for the frame (odd function entry, no handler).
- New env diagnostics: `BEER_THREAD_DIAGNOSTICS` now also logs thread done and argument dumps; unknown-handle waits always log `[WAIT] WaitForSingleObject(...) on an unknown handle`.
- RE8 40 s gate after these changes: no fatal/SIGILL/device loss (same heavy `[BD12 DROP]` PSO-compile-failure counts as before, still not compared to a baseline).
Next: find what changes rbx/r12 in the worker prologue (watch the register at `0x1404235ea` in gdb with keyboard input, or log registers around each API return in that thread), then the NVAPI ids 0xAEF96CA1 / 0xAC1CA9E0 and the DXIL path.

### Root cause of the post-launcher worker-thread hang: nested RtlUnwindEx context (2026-10-27)
- Symptom: after Play, GoT's init thread (`0x1404235a0`) waited on a garbage handle (`0x40a95d00000001` = rbx at entry of a game function) and exited, so the creating thread waited forever and no window appeared.
- Cause: the thread-name idiom `RaiseException(0x406D1388)` sits inside the game's `__try/__except`. Beer dispatches it, the guest `__C_specific_handler` (running nested on the host-call stack) calls `RtlUnwindEx` to resume at the `__except` landing pad. `beer_context_fix_caller` rewrote the captured CONTEXT's `Rip/Rsp` from `g_saved_guest_rsp` whenever the return address was inside the trampoline, but that value belongs to the OUTERMOST dispatch (the `RaiseException` call site) while the registers were the handler's (rbx = its scope-table pointer). `RtlUnwindEx` then resumed in the right function with the wrong `rbx`.
- Fix: `beer_dispatch_trampoline` now exports `beer_tramp_outer_ret` / `beer_tramp_nested_ret` (the return points after its two `call *%r10`s). `beer_context_fix_caller` rewrites from `g_saved_guest_rsp` only for the outer path; for the nested path it reads the trampoline's exact incoming `%rsp` (stored 0x120 above the frame base) and takes `Rip` from the guest return address there.
- Also added: `RaiseException` entry restores rbx/rbp/rsi/rdi/r12-r15 from the captured CONTEXT on return (flag `beer_raise_regs_clobbered`); `BEER_CHECK_NONVOLATILE=1` makes the outer trampoline path report any API whose host implementation returns with changed rbx/rbp/rsi/rdi/r12-r15 (`[ABI] ...`): it found `_register_onexit_function` changing rsi/rdi (a host implementation without `ms_abi`; not fixed); `BEER_SKIP_THREADNAME_EXCEPTION=1` skips 0x406D1388 dispatch (experiment only).
- Result: no more WAIT_FAILED; GoT creates its 2560x1440 game window and two swapchains (`CreateSwapChain #1/#2`), then crashes inside the NVIDIA driver (`libnvidia-glcore`, FA 0x0/0x8, via `queue_signal` -> `bd12_queue_submit` -> `vkQueueSubmit2` in one run, and elsewhere in another; the second run crashed before window creation, so it is a race between threads using Vulkan). `queue_signal` now validates the fence (`kind`, inner semaphore) and logs `invalid fence` instead of passing garbage to Vulkan; no such message appeared, so the crashing submit used a valid-looking fence.
- Next for GoT: serialize/inspect concurrent Vulkan use (queue lock covers submit; check descriptor/command-pool/BD12 object creation from several threads), identify the driver crash call (gdb with keyboard input; `bt` stops at the driver, so use a `VK_LAYER_KHRONOS_validation` run or `BEER_VULKAN_TRACE`-style logging), then NVAPI ids 0xAEF96CA1 / 0xAC1CA9E0, DXIL, and SM6.6.

### GoT driver crash after the launcher: shared Vulkan context destroyed with the window (2026-10-27)
- Symptom: after Play, `vkCreateSemaphore` (inside `bd12_fence_create`) or `vkQueueSubmit2` (from `queue_signal`) crashed inside the NVIDIA/Intel driver, in varying places; `[VULKAN] shared device initialized` was logged twice per run.
- Cause: `vulkan_presenter_destroy()` (run when the launcher window is destroyed) called `beer_vulkan_context_destroy()`, which destroys the VkDevice/VkInstance and `dlclose`s libvulkan, although BD12 (created by the game's GPU checks before the launcher closes) keeps the VkDevice and its `vkGetDeviceProcAddr` function table for the life of the process. The next window re-created the context; BD12 then called function pointers into a closed driver (the pointer resolved into `libvulkan_intel.so`, this laptop has an Intel iGPU too) or used a destroyed device. The validation layer (`VK_LAYER_PATH` with a manifest pointing at Steam's `libVkLayer_khronos_validation.so`, `VK_INSTANCE_LAYERS`, `DISABLE_MANGOHUD=1`) reported `vkDestroyDevice` with live BD12 objects (VkSemaphore, VkPipelineCache), which confirmed it.
- Fix: the presenter no longer destroys the shared context (renderer/vulkan/vulkan_presenter.c); the process-lifetime context is shared by BD12/BD11/presenter.
- Also kept: `dev_create_fence` / `queue_signal` validate their COM object kind and log `non-BD12 object` / `invalid fence` instead of crashing.
- Result: one Vulkan context for the whole run; GoT creates its 2560x1440 window and two swapchains (`CreateSwapChain #1/#2`) and stays alive. RE8 45 s gate: see below.
- Next blocker: right after `GetBuffer #2` the game calls `WaitForSingleObject(NULL, INFINITE)` (caller `0x140413a43`, per-frame event array in the graphics backend object, mode field `[+0x7c]==1`) and then null-dereferences (`FA=0x15xx/0x16xx`, recovered by the loader). The per-frame events are never created, so an earlier step of the game's D3D12/DXGI setup is failing silently. DXGI facts seen: the factory refuses `QueryInterface` for IDXGIFactory2 (`50c83a1c-...`) and IDXGIFactory5 (`7632e1f5-...`); the swapchain object (the D3D11 `BeerDxgiSwapChain`) exposes only IUnknown/IDXGISwapChain (vtable of 18 slots), so QI for IDXGISwapChain1-4 fails and a call to e.g. `GetCurrentBackBufferIndex` (slot 36) would read past the vtable. A DXGI 1.2-1.4 layer (Factory2/4/5 QI, `CreateSwapChainForHwnd`, SwapChain1-3 incl. `GetCurrentBackBufferIndex`, frame-latency waitable object) is the likely next work, together with finding which game step fails (`BEER_COM_DIAGNOSTICS=1` logs DXGI QI refusals).

### GoT after Play, session 2 (2026-10-28) — state at pause
Fixed since the driver-crash entry: BD12 DXGI swapchain (IDXGISwapChain1-4), DStorage runtime-load support (static TLS for later-loaded DLLs, DllMain on LoadLibrary, IOCP, DuplicateHandle of events, thread pools, volume APIs, NCrypt stubs, noncontinuable C++ throw dispatch, `STATUS_UNWIND_CONSOLIDATE`, E_NOTIMPL feature queries), `OpenThread` for non-table threads, real `SystemTimeToFileTime` / `SystemTimeToTzSpecificLocalTime`, `GetCursorInfo` / `GetPhysicalCursorPos` / `PhysicalToLogicalPoint`.
Current stop: guest null-deref at RVA 0xbc12c5/0xbc1308 (SIGSEGV with FA=0, "dead recovery cycle"). Those wrappers call a global function pointer at RVA 0x34db308 and use the returned object's vtable. The pointer is filled by the function at RVA 0xbc0e80 either from an engine singleton (path A) or by `LoadLibraryW("steamnetworkingsockets")` + `GetProcAddress("SteamNetworkingSockets_LibV12")` (path B). The crash follows `[STEAM] SteamNetworkingSockets012 unavailable in offline profile`, and steamnetworkingsockets.dll is in the game folder but no `[PE DLL] loaded` line appears for it. Next: run with `BEER_DLL_DIAGNOSTICS=1` to see whether that LoadLibrary fails, and give the game a real/no-op ISteamNetworkingSockets object if so. Not yet verified: window still black; RE8 gate not re-run after these changes.

### RE4 bring-up, session 7 — SEC_IMAGE sections now laid out like the native image mapper (2026-10-28)
RE4's Enigma stub writes an embedded stub DLL to `C:\Windows\Temp\evb*.tmp`, then does `ZwCreateFile` + `ZwCreateSection(SEC_IMAGE)` + `ZwMapViewOfSection` on it and `VirtualProtect`s/zero-fills SizeOfImage bytes of the view. Beer mapped the 0x600-byte file flat and read-only, so the fill faulted (`RVA 0xe85dac4`, which my first reading mislabelled as the host-stack boundary).
Fix (`platform/win32_nt_section.c`): SEC_IMAGE views are now a private region of SizeOfImage bytes with the headers and each section copied to its RVA (PE32/PE32+, invalid images -> STATUS_INVALID_IMAGE_FORMAT at map time); non-image views are mapped with the section's maximum rights and then reduced to the requested protection so a later NtProtectVirtualMemory can raise them. New unit test `test_image_section_layout`; `BEER_FILE_DIAGNOSTICS` logs `[SECTION] map ...`.
Result: RE4 again reaches the Valve wrapper's ownership-ticket check (`Application load error 6:0000065432`), the boundary documented in sessions 5/6; nothing further was attempted there (no ticket forging, no patching of the check).
Also fixed while gating on RE8: a DllMain run at LoadLibrary time executes on the host-call stack, but the TEB StackLimit/StackBase still described the guest stack, so `__chkstk` (AkConvolutionReverb.dll) probed unmapped pages and RE8 died after a bogus `[SYNC] Generic alloc` recovery. `guest_dll_initialize_all` now points the TEB stack bounds at the host-call stack for the duration. RE8 gate: 50 s run, no crash/fatal, BD12 and BD11 devices ready.

2026-10-28 Wine-oracle file/time, file-search, and environment contracts (retained): after the user confirmed the RE8 run was intentionally closed and healthy, the pending file-time increment was revalidated instead of being reverted. Beer now has truthful `GetFileTime`/`CompareFileTime` behavior and publishes its implemented seven-function FILETIME contract. A successful PRAGMATA run completed all four TLS callbacks with 304 Kernel32 exports and retained the second exhausted-lookup stop at RVA `0xf022e48`, fault `0x2fcc75280`; this family is not the lookup target. The next Wine-observed coherent family was directory enumeration: Beer already had real `FindFirstFileA/W`, `FindFirstFileExA/W`, `FindNextFileA/W`, and `FindClose` implementations, but exposed them only through workload imports. Publishing that seven-name first-party contract grew the PRAGMATA surface to 307; a successful sample again reached `0xf022e48`, fault `0x2fcc752c8`. Finally, Beer lacked ANSI environment lookup and both real set/delete variants, and a generated `SetEnvironmentVariableA` success stub shadowed any real implementation. Added case-insensitive Windows environment lookup, ANSI/Wide get and set/delete semantics, removed the shadowing stub, published the four-name environment contract, and extended environment tests. PRAGMATA reached the same second lookup with 310 exports and fault `0x2fcc75310`. No Wine code, DLL, address, or export inventory was copied; Wine calls only prioritized documented APIs Beer implements itself. RE8 passed the combined mandatory 75-second gate: ready BD12/BD11 devices, repeated 2560x1440 swapchain presentation, no guest Steam DLL/fatal/device-loss line, and termination only by external timeout. Logs: `/tmp/beer-prag-file-time-1.log`, `/tmp/beer-prag-file-search-{1..3}.log`, `/tmp/beer-prag-environment-1.log`, `/tmp/beer-re8-after-file-env.log`.

2026-10-29 CPU-only continuation while the primary GPU is unavailable: the current Beer baseline was rebuilt and run without requesting a graphics backend. PRAGMATA completed all four executable TLS callbacks and reproduced the same pre-graphics second Kernel32 lookup at RVA `0xf022e48`, fault `0x2fcc75310`; no Vulkan/BD12 initialization occurred before the stop. This confirms the current investigation is CPU/loader-only and does not require the repaired GPU. A fresh external Wine relay (observation only; no Wine code/data imported) showed the successful process calls documented `ExpandEnvironmentStringsW` 40 times and `ExpandEnvironmentStringsA` 9 times, while Beer had neither implementation. Added first-party ANSI/Wide `%NAME%` expansion with case-insensitive lookup, unknown-variable preservation, documented required-size semantics, and focused tests. Kernel32 now publishes 312 Beer-owned exports. Subsequent PRAGMATA samples exercised the pre-existing callback-2 nondeterminism: two selected the known `FNEM` sentinel transfer, several remained CPU-bound in callback 2 for 45-240 seconds, and four completed callbacks 2 and 3 but did not reach the second lookup within their bounded runs. No Vulkan/BD12 initialization occurred. The environment contract is structurally validated, but its effect on the second lookup remains runtime-pending until a conclusive successful-path sample is obtained. Logs: `/tmp/beer-prag-gpu-off-baseline.log`, `/tmp/beer-prag-expand-env-{1..12}.log`, `/tmp/beer-prag-expand-env-240.log`, and `/tmp/beer-prag-expand-env-cpu-sample.log`.

2026-10-30 CPU-only Wine-oracle follow-up: a fresh 35-second relay captured observed calls only and was compared with Beer's implementation table. `QueueUserWorkItem` was the most frequent missing documented Kernel32 contract (114 calls). Beer now implements it generically with a detached worker, per-thread TEB/GS setup, DLL thread attach/detach notifications, the existing protected guest/host ABI call boundary, Win32 BOOL/error behavior, and a stable first-party Kernel32 export. No Wine implementation, DLL, export inventory, constant, or title-specific data was copied. The loader and focused environment/Kernel32 contract tests pass. Four 75-second PRAGMATA samples did not conclusively reach the post-TLS resolver: one selected the known callback-2 `FNEM` transfer and three remained active in callback 2. Therefore this increment's effect on the second lookup remains runtime-pending. Logs: `/tmp/prag-wine-cpu-relay.log` and `/tmp/beer-prag-queue-work-{1..4}.log`. The GPU-dependent RE8 gate remains deferred until suitable graphics hardware is available.

2026-10-30 validation after newly added changes: rebuilt the loader serially and reviewed the new initial TLS/entry assembly boundary, `VirtualAlloc2`/aligned allocation support, `IsBadStringPtrA/W`, and the expanded first-party Kernel32 contract. Focused CPU tests pass for initial TLS/entry ABI, environment handling, API-set schema, Kernel32 contracts, and virtual memory/string probes; source diagnostics and `git diff --check` pass. The complete `make test-input` run passes every preceding test and still stops at the pre-existing `platform/win32_unwind_test.c:61` handler assertion. PRAGMATA now exposes 315 Beer-owned Kernel32 exports. Three serial CPU-only samples retained the known callback-2 split: one 75-second watchdog, one `FNEM` invalid continuation, and one run that completed all four TLS callbacks and remained active for the full 85-second external bound without reaching the old immediate second-lookup fault at RVA `0xf022e48`. This is encouraging but not yet conclusive because no API, Vulkan, or BD12 activity occurred during that successful-TLS window. Logs: `/tmp/beer-prag-after-new-changes.log`, `/tmp/beer-prag-updated-{1..3}.log`, and `/tmp/beer-test-input-after-new-changes.log`. GPU-dependent RE8 validation remains deferred.

### PRAGMATA Citrus adapter-contract checkpoint (memory-capped, current pause)

The pending `GetAdaptersAddresses` correction was completed and validated under a cgroup limit of 6 GiB RAM plus 1 GiB swap. Beer now returns one self-contained Windows x64 `IP_ADAPTER_ADDRESSES` record backed by the first active non-loopback host interface, including a real interface index, MAC address, MTU, interface type, operational status, link speed, and an IPv4 `IP_ADAPTER_UNICAST_ADDRESS`/`SOCKET_ADDRESS` when available. The previous implementation returned `ERROR_NO_DATA`/an unusable truncated prefix. New first-party layout coverage is in `platform/win32_ip_adapter.{h,test.c}` and is wired into `make test-input`.

Validation: serial loader build passes under the cap; the focused adapter layout test passes; source diagnostics and `git diff --check` pass. A 150-second capped PRAGMATA guest-Steam run still raises the deliberate `Fatal Error: Initialization error 3`. Its stack remains entirely inside the manually mapped `Citrus.dll` (not D3DKMT/GPU telemetry), including stable RVAs `0x525b17`, `0x53cc7d`, `0x53e4b0`, and `0x481d34`. Therefore the malformed adapter record was a genuine generic Windows-contract defect but is not the decisive Citrus initialization condition. No GPU spoof or Citrus-specific bypass was added. Log: `/tmp/beer-prag-ip-adapter-final.log`.

### RE4 re-check after the native-services work (2026-10-31, later)

The steamclient64 crash in the read-only check below came from this session's loader changes, not from RE4:
- Absolute Windows paths now resolve in `guest_dll_load`, so `LoadLibrary("c:\program files (x86)\steam\steamclient64.dll")`
  loaded and *executed* the real Steam client through the prefix symlink. `guest_dll_load` now refuses
  `steamclient64.dll`, so it is again only the data image backed by Beer's Steam emulation.
- The import-rebinding pass read names through the descriptor's name table. Without OriginalFirstThunk that
  table is the IAT, already overwritten, which caused a host fault at startup (masked by the `[SYNC] Generic
  alloc` recovery). Names now come from the thunk index (`g_snames`).
- Separately, the tracked `xwayland_backend.o`/`vulkan_presenter.o` were stale (same mtime as their sources,
  missing `xwayland_window_cpu_presenter`/`vulkan_readback_image_rgba8`); touching the sources rebuilt them.

Result: RE4 again stops at the documented Valve-wrapper ownership-ticket check, `Steam Error: Application load
error 6:0000065432` followed by TerminateProcess(54). CrashHandler.dll now loads as an application-local
module and tries to start `CrashReport.exe` as its out-of-process monitor; Beer refuses (SE_ERR_NOASSOC) and
startup continues. As before, the ticket check was not bypassed. Log: `/tmp/beer-re4-check-3.log`.

### RE4 read-only status check (2026-10-31)

Checked `/mnt/56A4064AA4062CD5/Games/Resident Evil 4/re4.exe` with the existing loader binary, without rebuilding or changing runtime code. The installation is present and internally consistent at the metadata level: `steam_appid.txt` and `steam_emu.ini` both identify app `2050650`; the package contains the larger application-local `steam_api64.dll` and the smaller `steam_api64.rne` original library. The run used the approved shader translator and a 6 GiB RAM / 1 GiB swap cap; no OOM occurred.

Current behavior differs from the earlier session-7 ticket-check boundary. Beer starts in offline-facade mode, maps the executable and bundled MSVC runtime DLLs, then later loads `steamclient64.dll` at its preferred base. Startup does not reach Vulkan, BD11, or BD12. The guest crash handler attempts to launch `CrashReport.exe` through unsupported `ShellExecuteExW`, and the terminal fault is a null access inside `steamclient64.dll` at module RVA `0x8aa9f9`. This is currently a Steam/runtime-module path failure, not a graphics failure. No RE4 process remains. Log: `/tmp/beer-re4-status-20261031-054514.log`.

This check used the already-built loader because the workspace contained unrelated existing changes (`android/guestcpu_fex.cpp` and `android/apk/out/`). The status therefore describes that binary exactly and should be reconfirmed after the next deliberate loader rebuild.

### Native Windows compatibility boundary for RE4 and protected VFS work

The project policy is now explicit in `docs/windows-loader-compatibility-policy.md`. RE4 may expose generic loader defects, but it must never select behavior by executable name, app ID, hash, RVA, byte signature, protection brand, or package-specific asset. Beer will not patch guest code, force branches, forge ownership tickets/signatures, or reproduce a package's bypass logic.

The acceptable investigation is native Windows compatibility: preserve already loaded/KnownDLL module identity, then route unresolved application-private opens through the same native file/section layer that Windows uses, including guest-installed `Nt*`/`Zw*` hooks. If that layer supplies an image, normal relocation, import binding, TLS, `DllMain`, protection, path identity, and `PEB->Ldr` publication apply. If it declines, normal application search and explicit Beer fallback policy continue. This rule must be covered by title-independent virtual-file/section tests before being retained for RE4.

The intended RE4 outcome is therefore not a Beer-created crack. Its existing package-visible module arrangement should be selected naturally if Beer's Windows file/section semantics are correct. RE8 and other facade-mode titles remain mandatory regression gates when runtime work resumes.

### RE4 application-proxy thread bootstrap and graphics checkpoint (current)

The application-local proxy path now exercises the documented thread bootstrap it uses on Windows. Beer had real `CreateToolhelp32Snapshot`, `Thread32First`, `Thread32Next`, and `FlushInstructionCache` implementations later in `g_impls`, but older generated zero stubs with the same names appeared first; `find_impl()` therefore returned the stubs. The duplicate table entries were removed so the real contracts are reachable. `CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, process_id)` now ignores `process_id`, matching Windows' thread-snapshot contract.

A 6 GiB RAM / 1 GiB swap capped RE4 run confirms the proxy now calls `CreateToolhelp32Snapshot`, enumerates its Windows-visible thread list, and flushes its patched instruction range. The package proceeds through the application-local `winmm.dll`/`steam_api64.dll` chain, reaches DXGI/D3D12 initialization, and creates a BD12 device on the Intel UHD 770. The previous ownership-ticket stop is no longer the active blocker. The current deliberate exit is the RE Engine message `Your GPU was not supported. Please check your GPU Driver.` after `CheckFeatureSupport`; this is a graphics-feature reporting boundary, not the loader/thread bootstrap.

RE8 passed the mandatory 75-second gate after this correction: ready BD12 and BD11 devices, repeated 2560x1440 swapchain creation/presentation, no fatal loader error, and termination only by the external timeout. Focused filesystem/Kernel32 contract tests, CLI smoke tests, diagnostics, and `git diff --check` pass. Logs: `/tmp/beer-re4-toolhelp.log`, `/tmp/beer-re8-after-toolhelp.log`.

### Chained Together address-wait and Steam boundary (current)

The previous direct-shipping-executable run was trapped in a busy loop because `WaitOnAddress` resolved to a zero stub and returned immediately (about 58 million calls in the bounded trace). Beer now has a first-party address-wait backend in `platform/win32_address_wait.{c,h}` with focused concurrency coverage in `platform/win32_address_wait_test.c`. It supports Windows' 1/2/4/8-byte comparisons, immediate return when the value differs, zero/finite/infinite timeout behavior, and `WakeByAddressSingle`/`WakeByAddressAll`. The three real implementations are registered exactly once and are part of `make test-input`.

Validation under the 6 GiB RAM / 1 GiB swap cap: the standalone address-wait test passes, the serial loader build passes, source diagnostics are clean, and the 120-second direct launch no longer spins in `WaitOnAddress`. The shipping executable completes both TLS callbacks, initializes Steam metadata for app `2567870`, obtains the local Steam user ID, requests `SteamUtils010`, `SteamUser023`, `SteamFriends017`, `STEAMREMOTESTORAGE_INTERFACE_VERSION016`, `STEAMUSERSTATS_INTERFACE_VERSION012`, and `STEAMAPPS_INTERFACE_VERSION008`, and reaches DXGI plus ready BD12/BD11 devices on the Intel UHD 770.

The first remaining service boundary is now Steam online/user services rather than synchronization or graphics. Beer reports these interfaces unavailable: `SteamMatchMakingServers002`, `SteamNetworking006`, and `SteamMatchMaking009`. This is the expected point at which a title that requires a live Steam user/session needs an official-session broker or truthful implementations backed by a real authenticated service; Beer must not fabricate remote users, lobbies, ownership, or networking state. Log: `/tmp/beer-chained-address-wait.log`.

### Merge of main (3240eb5: PRAGMATA, Ghost of Tsushima, Sekiro) into main2 (2026-10-30)

Conflict resolutions (both sides kept unless noted):
- Command line: main's argument builder (`g_cmdline_a/w`, `beer_set_guest_arguments`); `--cmdline=` (child loaders
  created by CreateProcess) now overrides it through `beer_set_command_line`.
- Fake system DLLs: main's per-module export tables. main2's direct-syscall support moved onto ntdll's own list
  (Nt*/Zw* stubs `mov r10,rcx; mov eax,ssn`, `g_ssn_names`), other stubs keep the `xchg ax,ax` anti-hook prefix,
  and kernel32/kernelbase export every Beer-implemented name the real modules export (`g_kernel32_export_names`), so
  by-hash resolvers find GetSystemFirmwareTable etc.
- Duplicates resolved by keeping the more complete implementation: main2's WinVerifyTrust, overlapped I/O (pipes;
  IOCP errors pass through), named file mappings, NVAPI (`win32_nvapi.inc`); main's GetCursorInfo, InitOnce*,
  NtQuerySystemInformation (+ SystemKernelDebuggerInformation 0x23), DllMain guard (merged into
  `guest_dll_initialize_one` with dependency-first ordering), exception record allocation (+ int 2dh decoding).
- GetModuleHandle names are normalised like Windows (base name, `.dll` appended) and the executable's own name
  resolves to its image (RDR2's 1911.dll imports from RDR2.exe; main returned NULL and mapped a second copy).
- Executable TLS: main runs process-attach callbacks by default. A faulting callback no longer exits (release the
  loader lock, continue to entry; `BEER_EXECUTABLE_TLS_STRICT=1` restores fail-fast); `BEER_NO_EXECUTABLE_TLS=1`
  skips them; main2's thread-attach callbacks became opt-in (`BEER_EXE_THREAD_TLS=1`): RDR2's Arxan thread callback
  left a worker spinning. Heap handles now point at a minimal `_HEAP` header (Flags = HEAP_GROWABLE): Arxan's TLS
  anti-debug read PEB->ProcessHeap->Flags and faulted on the old fake handle 1.
- GetThreadContext reports clear debug registers instead of failing (callers read stack garbage as breakpoints).
- D3D12 CheckFeatureSupport answers FEATURE_LEVELS, FORMAT_SUPPORT (from vkGetPhysicalDeviceFormatProperties) and
  GPU_VIRTUAL_ADDRESS_SUPPORT truthfully instead of main's zeroed "unsupported".

**Open regression (RDR2):** with the merged tree RDR2 reaches its main menu, but Story shows "Social Club failed to
load" / the quit alert. API comparison against a clean pre-merge build (3fc9b46, setarch -R) located it: the game's
adapter-setup InitOnce callback (img+0x2675a94: D3D12/DXGI/Vulkan probing, then SMBIOS via GetSystemFirmwareTable)
fails and is retried ~65k times; after D3D12CreateDevice the merged build also calls D3D11CreateDevice and creates a
second BD12 device, which the pre-merge build never does. Not CheckFeatureSupport (E_NOTIMPL experiment unchanged)
and not the executable TLS callbacks (unchanged with BEER_NO_EXECUTABLE_TLS=1). Suspect main's BD12/DXGI changes
(bd12_com.c +457 lines, swapchain/factory plumbing); reverting graphics/ alone does not link.

### RDR2 after the merge: Social Club error fixed (2026-10-31)

- Cause: "One function, one address" was lost. main's GetProcAddress returns the export stub inside the fake system
  DLL image (`fake_pe_export_address`), while import slots still held Beer's dispatch thunks. RDR2's 1911.dll hooks
  kernel32 exports by patching the GetProcAddress address (5-byte jmp); pre-merge it patched the thunks (0x4000xxxx)
  that every import also used, after the merge it patched the stubs (0xfeeexxxx) that no import used, so the crack's
  Social Club/activation redirections never ran and the game reported "Social Club failed to load".
- Fix (generic): `fake_pe_rebind_imports` points every import slot that still holds a dispatch thunk for a fake
  system module (kernel32, kernelbase incl. api-ms-win-core/ext-ms-win sets, ntdll, user32, advapi32, win32u) at that
  module's export, right after the PEB is populated (export images are built there) and for DLLs resolved later.
  Imports, GetProcAddress and export-table walks now agree, as on Windows.
- Found by API-call diffs against a clean pre-merge build (worktree of 3fc9b46, run with `setarch -R`): the
  `VirtualProtect(addr, 5, PAGE_EXECUTE_READWRITE)` patch sites moved from thunks to stubs.
- RDR2 still needs `BEER_NO_EXECUTABLE_TLS=1` (main runs exe TLS callbacks by default; RDR2's Arxan callback then
  leaves a worker spinning in Sleep(0) with no frames).
- VariantInit/VariantClear stubs from main, dropped while resolving the missing-exports conflict, are restored.

### Sekiro after the merge: invisible objects and 10 fps fixed (2026-10-31)

Gameplay went from ~9 fps to ~40-45 fps in the same scenes (60 fps cap reached on the title and menus), and loading
screens from ~10 fps to ~40-60 fps; tessellated objects render again. Everything below is generic (BD11 = every D3D11
game, BD12/loader = every game). Measure with `BEER_BD11_FPS=1` (fps, worst frame, `gpu-wait` and `present` ms per
second) and `BEER_BD11_STATS=1` (now also barriers/render passes per frame and deferred Map types/sizes).

- **Invisible objects = tessellation.** BD12 pipelines only had VS/PS and BD11 skipped every draw with HS/DS bound
  (Sekiro: 73 HS / 88 DS / 28 GS). `BD12GraphicsPipelineDesc` now carries hs/ds/gs (five stages, per-stage descriptor
  bindings, `VkPipelineTessellationStateCreateInfo` with the patch size read from the hull shader's
  `dcl_input_control_point_count`, push constants for all stages). The D3D12 PSO parser keeps DS/HS/GS bytecode
  (graphics desc and pipeline streams). Patch-list topology is resolved per draw against the bound pipeline (a
  pipeline without tessellation still draws 3-point patches as triangles). If an extra stage fails to translate or
  the pipeline fails, BD12 retries with VS/PS only (the old behaviour) instead of losing the draw.
- **Present waited for the GPU every frame** (`b11_flush(dev, 1)`), so CPU recording and GPU rendering never
  overlapped. Present now submits and only blocks when the GPU is `BEER_BD11_FRAME_LATENCY` frames behind (default
  2, 1 = old behaviour). The command-allocator ring grew from 3 to 16. STAGING Map now waits only for GPU work that
  really uses that resource (staging->GPU copies record a use serial). 9 -> 21 fps.
- **~25,000 pipeline barriers per frame** (counted per call site): every buffer UpdateSubresource was a
  barrier + vkCmdUpdateBuffer + barrier, plus a redundant third barrier in BD11, and each barrier also ended the
  render pass. Small (<= 64 KiB) DEFAULT constant/vertex/index buffers (no SRV/UAV/stream-out views) are now
  *renamed*: the update writes a fresh host-visible slice on the CPU (copying the rest of the previous version) and
  the buffer points at it; no GPU copy, no barrier. A GPU copy into such a buffer moves it back to device memory.
  `BEER_BD11_NO_RENAME=1` disables it. Barriers 25k -> ~550 per frame, 21 -> 33 fps.
- **Upload slice pool** (`b11_slice_get/retire`, bd11_dev.c): power-of-two slices 256 B .. 32 MiB placed in shared
  4 MiB+ UPLOAD heaps, recycled when the retire fence passes. Also replaces the committed buffer (vkAllocateMemory +
  heap zero fill) every texture/large-buffer UpdateSubresource created.
- **Deferred-context Map**: DISCARD now hands the game a fresh slice (no PROT_NONE scratch, SIGSEGV per page,
  mmap/munmap or page diff) and records `B11_OP_BUFFER_RENAME`, which makes the slice the buffer's contents when the
  list executes; later NO_OVERWRITE maps of that buffer in the same list write into the same slice. The lazy scratch
  remains for maps without an earlier discard in the list (`BEER_BD11_LAZY_MAPS=1` forces it everywhere). Buffer
  SRV/UAV views resolve against the buffer's current version, so renamed dynamic buffers no longer read a stale
  VkBuffer (this was already wrong for the old DISCARD ring). 33 -> ~40 fps.
- **Descriptor set reuse (BD12, all games)**: `bd12_descriptor_set_for_writes` keys sets by their exact contents
  (handles, offsets, ranges, layouts) per command allocator and device epoch, so draws with the same bindings reuse a
  set instead of vkAllocateDescriptorSets + vkUpdateDescriptorSets; unchanged sets are not re-bound
  (`BEER_BD12_NO_SET_CACHE=1` disables). BD12's per-draw timing clock now only runs with `BEER_BD12_PROF`.
- **Loader**: glibc's per-thread malloc cache is raised to 1024 chunks per size via `GLIBC_TUNABLES` on the existing
  re-exec (D3D11 deferred-context workers spent a third of their time on contended malloc arena locks;
  `BEER_MALLOC_TUNE=0` opts out). CreateEvent reuses closed ids from a FIFO instead of scanning the table.
  EnterCriticalSection skips the two locked compare-and-swaps once the section is initialised.
  WaitForMultipleObjects sleeps on a futex that SetEvent/PulseEvent/ReleaseSemaphore/ReleaseMutex bump instead of a
  fixed 1 ms nanosleep (still a 1 ms poll for thread/process/timer handles).
- Merge fallout fixed on the way: FMOD queried IMMEndpoint on Beer's WASAPI device, got E_NOINTERFACE and crashed;
  the device now implements IMMEndpoint (GetDataFlow = eRender). libvkd3d-shader (DXBC translation) is also found in
  Debian/Ubuntu Steam installs (`~/.steam/debian-installation`, `~/.steam/steam`), snap and flatpak Steam; without it
  no Sekiro shader translated.
- Where the time goes now (Sekiro gameplay, ~42 fps): the D3D11 render thread that replays command lists runs ~67% of
  wall time (23% inside the NVIDIA driver recording Vulkan, the rest BD11 op replay: `apply_state`, `execute`,
  `use_srvs`, cache misses on objects recorded by other threads) and the game's main thread waits for it; GPU ~50%,
  no GPU waits. Next steps: cheaper op replay (fewer refcount atomics, tracking the highest bound SRV slot, avoiding
  per-op payload mallocs) or recording replay into several command buffers in parallel.
- RDR2 (Vulkan renderer, not BD12) re-checked with these changes: reaches the main menu at ~52 fps.

### Sekiro: sound, E key, stack probes (2026-10-31)
- **No sound** had four causes, all generic:
  1. `IMMDeviceEnumerator::GetDevice` was unimplemented. FMOD gave up on WASAPI and the game never called `EventSystem::init`.
  2. WASAPI accepted only `WAVE_FORMAT_PCM`. FMOD Ex uses `WAVE_FORMAT_EXTENSIBLE` (16-bit PCM for the first system, 32-bit float for later ones). Both are accepted now; float clients are always converted to PCM16 on `ReleaseBuffer`.
  3. `CreateWaitableTimer*` were stubs returning NULL, and FMOD's mixer needs one. Timers are now events signalled by one host thread: `SetWaitableTimer(Ex)`, `CancelWaitableTimer`, periodic and absolute or relative due times. Completion routines (APCs) are not run.
  4. `GetBuffer(0)` failed. Windows allows it when the buffer is full. FMOD took the failure as a lost device (`FMOD_ERR_OUTPUT_DRIVERCALL`) and closed and reopened its output about once a second, so almost nothing played.
  - Checked by recording Beer's PipeWire stream: one stable stream with real signal.
- **Crash once audio worked: TEB stack bounds during API calls.** Implementations run on the 1 MiB host call stack, but `gs:0x8`/`gs:0x10` still described the guest stack. FMOD's `EventSystem::load`, called from Beer's FMOD hook, probes with `__chkstk` against `StackLimit` and hit the guest stack's guard page. The dispatch trampoline now switches the TEB bounds to the host stack on the outermost entry and restores them on return.
- **E key "works only sometimes".** The DirectInput press latch was shared: the first of Sekiro's four keyboard (and mouse) devices to poll cleared it, so a tap between two polls was lost on the other three. Presses are now counted, and each device remembers the counts it has reported.
- **Render-thread replay (untested in gameplay at commit time).**
  - Renamed buffers keep a cached CPU copy, so partial `UpdateSubresource` calls no longer read the old upload slice (write-combined memory, very slow to read).
  - SRV binding keeps each bound view's resource plus a per-stage high-water mark, so `unbind_hazards`, `use_srvs` and state clears scan only used slots without dereferencing views. Rebinding the same view is skipped.
- `BEER_THREAD_DIAGNOSTICS` now prints the requested stack size.
- **Open:**
  - In the last two runs the game called `ExitProcess(0)` after a few Enter presses on the title menu, probably a menu "Quit" selection. Not yet confirmed to be unrelated to the replay changes.
  - Gameplay frame rate is about 30–40 fps in combat.

### Merge of origin/main2 (RDR2, Sekiro, audio, manager) into main (PRAGMATA, RE4) (2026-11-01)
- **Syscalls, one mechanism.** main2's seccomp trap on the 0x1000+ range is removed. Normal `Nt*` calls through ntdll use main2's direct stubs, which jump straight to the implementation with no signal. Stubs for services that have a Windows 19045 number also carry the real number (`4C 8B D1 B8 <ssn> 48 B8 <impl> FF E0`). Syscall User Dispatch traps only direct `syscall` instructions (protected titles), so only those pay the signal cost. `BEER_NO_SYSCALL_EMULATION` disables both; `BEER_SYSCALL_DIAGNOSTICS` traces. If SUD is unavailable (FEX/Android), install fails quietly and the stubs still work.
- **Duplicate implementations, one kept each:**
  - `WaitOnAddress`: platform/win32_address_wait.c. The wake path now always broadcasts, so a bucket collision can no longer lose a wake.
  - `ShellExecuteEx*`: main2's `beer_shell_open`. The SHELLEXECUTEINFO offsets are corrected (`hInstApp` +0x38, `hProcess` +0x68), and logging is added.
  - `NtQueryInformationProcess` / `NtQueryVirtualMemory`: main2's, plus current-process checks, classes 12/29/36, and real `/proc/self/status` VM counters.
  - Toolhelp: main2's snapshot. Thread entries come from the loader's guest thread table (Windows TIDs).
- **Stubs that shadowed real code** (the missing-exports table is searched first): `Process32*`, `RtlInitUnicodeString`, `NtOpenSection` and `SetEnvironmentVariableW` were removed.
- **Fake-module export rebinding:** names are now taken from the thunk index, not the IAT, and rebinding is deferred until the fake export tables are ready. An early build had left user32 with 0 exports. Ordinal imports no longer crash the shared-thunk loop.
- **New impls exposed by the merge:**
  - `SwitchToThread`.
  - `PropVariantToStringAlloc` and `PropVariantClear`. PRAGMATA reads the WASAPI endpoint name through these. The generic S_OK stub left the string unset and the game crashed in `wcslen(NULL)`.
- **Checked:**
  - `make test-input` passes, up to the pre-existing unwind assertion.
  - RE8 75 s gate passes (BD12/BD11 ready, no fatal).
  - Sekiro runs.
  - RE4 reaches its GPU check.
  - PRAGMATA again reaches "Unsupported graphics card" (parked until the NVIDIA GPU returns).
  - RDR2 was not tested: it is not installed on this machine.

### RE9 (Resident Evil Requiem): "Unsupported graphics card" fixed; anti-tamper layout sensitivity remains (2026-10-31)

**The GPU check.** The capability function at exe 0x141a75000–0x141a78300 queries ~30 D3D12 features, then aborts with
message 0x5182 ("Unsupported graphics card") when `D3D12_OPTIONS11.AtomicInt64OnDescriptorHeapResourceSupported` is
FALSE (it reads `CheckFeatureSupport(40)` into r15b, exe 0x141a7715d–0x141a771d6). An RTX 2070 supports this; BD12
just never enabled or reported it. Generic changes, all derived from the Vulkan device:

- **Vulkan device:**
  - 64-bit atomics enabled: `shaderBufferInt64Atomics` and `shaderSharedInt64Atomics`.
  - Native 16-bit enabled: `shaderFloat16` plus 16-bit storage access.
- **CheckFeatureSupport** now reports real values instead of zeros:
  - OPTIONS: resource binding tier 3 with descriptor indexing, typed UAV loads, fp64, logic op, heap tier 2.
  - OPTIONS1: WaveOps and Int64 ops.
  - OPTIONS4: Native16Bit.
  - OPTIONS9 / OPTIONS11: 64-bit atomics.
  - Shader model: up to 6.6 when dxil-spirv loads (5.1 otherwise).
  - Root signature: up to 1.2.
  - Queue priority.
- **Bugs fixed:**
  - ARCHITECTURE reported the GPU as cache-coherent UMA (a stray 0xb000).
- **ID3D12Device:**
  - Device3–9 are exposed regardless of ray tracing.
  - Device8's RESOURCE_DESC1 methods forward to the existing code.
  - Device4's `GetResourceAllocationInfo1` is implemented.
  - Bug fixed: `iid_device4` had one wrong byte, so Device4 never matched.
- **DXGI:**
  - Factory2–7 with a real `CreateSwapChainForHwnd` (DESC1 → DESC). Slot 15 used to be a no-op returning S_OK.
  - `IDXGIAdapter4` (GetDesc3).
  - `IDXGIOutput1`–`6`: GetDesc1 describes an SDR sRGB output. RE9 queried Output6 without checking the HRESULT and
    crashed on the NULL result.
- **System queries:**
  - `D3DKMTOpenAdapterFromLuid`/`FromHdc`/`CloseAdapter`/`QueryAdapterInfo` (platform/win32_d3dkmt.inc): WDDM 2.7,
    UMD/KMD driver version, adapter type, segment sizes. These used to be the generic stub "succeeding" with zeros.
  - DXGI `CheckInterfaceSupport` now uses the same driver version (NVIDIA 595.91 → 32.0.15.9591).
  - `NvAPI_GPU_GetArchInfo` (0xD8265D24), with the architecture taken from the PCI id range.
  - `GetAdaptersInfo`, from the first active host interface (real MAC). The stub's success-without-data made RE9's
    start-up crash or hang.
- **ntdll:**
  - `Nt*`/`Zw*` exports now carry the complete 32-byte Windows stub. The `syscall` instruction is served by Syscall
    User Dispatch.
  - Context-switching services (NtContinue, NtRaiseException, NtCallbackReturn, NtTestAlert) keep the direct jump.
  - RE9's protection validated these bytes and fell back to service number -1 for all 42 of its direct syscalls.
  - `BEER_SHORT_NT_STUBS=1` restores the old stubs.
- **Diagnostics:**
  - `BEER_GUEST_STACK_WORDS=<n>` deepens the guest stack scan printed at TaskDialog / FatalAppExit. RE Engine's error
    routine has a 150 KiB frame; 40000 reaches its caller.
  - Refused `ID3D12Device` QueryInterface IIDs are logged.

**Remaining blocker: the anti-tamper depends on memory layout.**
- TLS callback[2] (exe RVA 0x16f21780) ends in a computed `ret` to 0. The result depends only on where the main
  guest stack sits:
  - 0x1000000 and 0x10000000 pass.
  - 0x1800000, 0x80000000, 0xa000000000 and the fixed (ASLR off) 0x7fffef5ff000 fail.
  - With `BEER_ASLR=1`, about half of runs pass.
  - Since main2's ASLR-off re-exec (for RDR2), RE9 therefore fails every run by default.
- Past the GPU check, protection code at exe 0x15c3d8096 reads `hi32(host pointer) | 0x078c5ee0`. It combines two
  allocations that it assumes share a 4 GiB window; Linux's top-down mmap breaks that.
- Both point to the same root cause: Beer's guest address space doesn't look like Windows' bottom-up, compact
  allocation (low thread stacks, VirtualAlloc regions clustered together).
- The proper fix is a Windows-like address-space allocator for guest stacks and `VirtualAlloc`. That is a separate
  project, and it affects every game.
- An experiment that only moved stacks below 4 GiB was not enough (thread stacks below the main stack made callback[2]
  fail again), so it was reverted.
- Tools:
  - scratchpad `re9try.sh` retries with `BEER_ASLR=1` until the callback passes.
  - `BEER_EXCEPTION_DIAGNOSTICS=1` shows the SEH walk.

### Windows-style address space and other generic fixes (RE9Compat, 2026-11-01)

- **Bottom-up guest memory (platform/win32_virtual_memory.c):**
  - `VirtualAlloc`/`VirtualAlloc2`/`NtAllocateVirtualMemory` without an address now place regions like Windows:
    lowest free range in [64 KiB, 4 GiB), first fit, 64 KiB granularity, mapped with `MAP_FIXED_NOREPLACE`.
  - Host mappings found in the way are remembered and skipped. Freed ranges are reused.
  - `MEM_TOP_DOWN` keeps top-down placement. When the low range is full, allocation falls back to the old placement.
  - The main guest stack and every `CreateThread` stack also come from this range, sized like Windows: the larger
    of the image's SizeOfStackReserve and the requested size, plus a guard page. Stacks are released at join.
  - `BEER_TOPDOWN_VM=1` restores the old layout.
  - Why it matters:
    - Images without `DYNAMIC_BASE` get deterministic low allocations on Windows, and code can keep their pointers
      in 32 bits.
    - With this change, RE9's start-up TLS callback passes on every run, including the default ASLR-off layout
      (it used to fail every run).
- **Complete Windows 10 19045 (22H2) system-service table** (473 services, from j00ru/windows-syscalls). Every Nt/Zw
  stub now carries the real number instead of an invented 0x8xx one.
- **Real thread affinity:**
  - `NtSetInformationThread(ThreadAffinityMask)`, `SetThreadAffinityMask` (returns the previous mask) and
    `SetThreadGroupAffinity` call `pthread_setaffinity_np`.
  - Windows processor N maps to host CPU N.
  - All three used to be ignored.
- **`BEER_CRASH_MAPS=<file>`** copies /proc/self/maps at a fatal fault.
- **RE9 status:** stopped. The installed copy is a cracked package. Its crack module (voices38.v38, preferred base
  0x3b400000; next to it, steam_api64.v38 is the original Steam library set aside) rewrites game code at run time,
  and the rewritten code faults (exe 0x15cca29a8). Making that module work would mean debugging DRM-bypass logic,
  which is outside this project's policy. The generic fixes above stand on their own; RE9 needs testing with a
  legitimate copy.

### RE9 Wine behavioral cross-check (2026-11-01)

Wine 10.0 was used only as an external behavior oracle on the remote RTX 2070 SUPER machine. No Wine DLL, source,
export inventory, address, or implementation was copied into Beer.

- Wine loads the same application chain as Beer:
  `re9.exe -> dstorage.dll -> dstorage.v38 -> steam_api64.v38 -> voices38.v38`.
- Both environments map `voices38.v38` at its preferred base `0x3b400000`.
- Wine observes the same `voices38.v38` process-attach writes: it changes the RE9 pages around
  `0x14f22a000`, `0x14fa2c000`, `0x1412046e8`, `0x141a79e07`, `0x140667926`, and `0x140667b0b` with
  `VirtualProtect`, then continues into Streamline and graphics initialization.
- Beer likewise reaches Streamline, creates its window, initializes BD12 with ray tracing, and completes the
  engine capability queries, but later faults in rewritten RE9 code at RVA `0x1cca29a8`.
- The first concrete generic Windows-contract difference during `voices38.v38` attach is thread context support:
  Beer resolves `ntdll!ZwGetContextThread` and `ntdll!ZwSetContextThread` to failing stubs, while Wine provides
  the corresponding native services. The application obtains both through `GetProcAddress` before rewriting code.
- This is a candidate generic loader/runtime gap, not evidence for an executable-specific patch. A correct fix must
  implement AMD64 `CONTEXT` get/set semantics for Beer's thread handles, including safe cross-thread capture and
  resume, and share behavior between `Get/SetThreadContext` and `Nt/ZwGet/SetContextThread`.
- Do not change these APIs speculatively: the remote SSH endpoint went offline before Beer syscall/API tracing could
  capture the exact handles, context flags, and calls. No loader binary was uploaded from this comparison.

Oracle logs on the remote host: `/tmp/re9-wine-oracle.log`, `/tmp/re9-wine-relay.log`, and
`/tmp/re9-wine-context.log`. The last Beer baseline remains `/tmp/beer-re9-current.log`.

### RE9 thread-context cross-check resumed (2026-11-01)

- The remote SSH endpoint was restored and the Wine-derived lead was tested without copying Wine code, DLLs, or
  export inventories into Beer.
- An instrumented Beer build proved that `voices38.v38` does not merely resolve the context APIs: its worker makes
  the direct Windows 10 19045 service call `NtGetContextThread(0xFFFFFFFFFFFFFFFE, context)` with
  `ContextFlags = 0x00100010` (`CONTEXT_AMD64 | CONTEXT_DEBUG_REGISTERS`). It does not call `NtSetContextThread`
  on the observed attach path.
- Beer previously returned `STATUS_NOT_IMPLEMENTED`. A generic undebugged-process implementation now accepts the
  current-thread pseudo handle and clears only Dr0/Dr1/Dr2/Dr3/Dr6/Dr7, preserving the caller's requested flags and
  every unrelated `CONTEXT` field. Invalid handles/pointers still return NT errors; other context groups remain
  explicitly unsupported rather than receiving fabricated state.
- The same Wine-visible attach sequence is now reproduced: `voices38.v38` obtains the service, applies its documented
  `VirtualProtect` changes, loads the adjacent Steam runtime, and returns from `DLL_PROCESS_ATTACH`. The query now
  succeeds (`STATUS_SUCCESS`) instead of `STATUS_NOT_IMPLEMENTED`.
- The later fault at RE9 RVA `0x1cca29a8` / address `0x3cdfc49e` is unchanged. Therefore clear debug-register
  reporting is a real generic Windows compatibility correction, but it is not the remaining cause of the package's
  runtime-rewritten-code failure. Do not broaden this into speculative cross-thread CONTEXT mutation or an
  executable-specific patch without another observed generic contract difference.
- Local capped build and source diagnostics pass. Only the rebuilt `loader` binary was uploaded remotely. Logs:
  `/tmp/beer-re9-context-probe.log`, `/tmp/beer-re9-context-flags.log`, `/tmp/beer-re9-debug-context.log`, and
  `/tmp/beer-re9-attach-api.log`.

### RE9 initial-stack ordering, OPTIONS3, and reserved resources (2026-11-01)

- Wine-oracle comparison found a generic process-initialization ordering difference: Windows/Wine reserves the initial
  thread stack before dependency `DllMain` callbacks, while Beer previously initialized dependencies first. Reserving
  the stack first moved `voices38.v38`'s 0x21537000-byte allocation from `0x00410000` into the Windows-like low-address
  range and removed the old fault at RE9 RVA `0x1cca29a8`. This is loader ordering, not an executable patch.
- BD12 now reports `D3D12_FEATURE_D3D12_OPTIONS3::CastingFullyTypedFormatSupported` because its Vulkan image/view
  implementation already uses mutable-format resources and compatible typed views. Unsupported OPTIONS3 fields remain
  zero. Streamline's typed-format capability error disappeared on the remote RTX 2070 SUPER.
- The next deliberate abort was `ID3D12Device::CreateReservedResource` (vtable slot 30) returning `E_NOTIMPL` from guest
  RVA `0x2e5573`. BD12 now implements a conservative **fully resident fallback**: it creates an ordinary committed
  buffer/image with the requested resource description and state, marks the COM object as reserved, and reports no
  associated heap through `GetHeapProperties`. This is not sparse/tiled residency; queue tile-mapping methods remain
  no-ops, so true partially resident resources still need a Vulkan sparse-binding backend.
- Added COM contract coverage that slot 30 returns a valid resource instead of `E_NOTIMPL`. The local serial loader build,
  source diagnostics, and whitespace validation pass under the 6 GiB RAM / 1 GiB swap cap.
- Only the rebuilt `loader` binary was uploaded. The previous remote binary is backed up as
  `/home/tejas/Projects/BeerLoader/loader.before-reserved-20261101`.
- Remote result: the prior `Fatal D3D error (3, E_NOTIMPL, 0x80004001)` is gone. RE9 advances through Streamline, DXGI,
  BD12, input setup, WMI, and Media Foundation startup. The next failure is a later unhandled exception in dynamically
  generated/manual-mapped code at `0x23626264` (near-null read at `0x100`), followed by the game's crash reporter. No
  further runtime contract was started in this pass. Log: `/tmp/beer-re9-reserved.log`.

### RE9 AppUserModelID and address-change contracts (2026-11-01)

- The generated-code fault after Media Foundation startup remains at the same relative runtime location and still
  dereferences the state pointer value `0x100`. Dynamic callback unwind lookup and language-handler dispatch are valid;
  the handler declines the access violation.
- Two pre-fault false-success stubs were replaced with documented Windows behavior:
  - `GetCurrentProcessExplicitAppUserModelID` now clears the output and returns
    `HRESULT_FROM_WIN32(APPMODEL_ERROR_NO_APPLICATION)` (`0x80073D57`) until an ID is set. The setter stores process-wide
    state, and successful getters return independent `CoTaskMemFree`-compatible copies.
  - `NotifyAddrChange` now starts a pending asynchronous request instead of returning success with untouched outputs. It
    supplies a closeable notification handle, sets `OVERLAPPED.Internal=STATUS_PENDING`, returns `ERROR_IO_PENDING`, and
    supports `CancelIPChangeNotify` with cancelled completion state. Closing the handle removes the pending request.
- Both contracts have opt-in self-tests (`BEER_SELF_TEST_APP_USER_MODEL_ID=1` and
  `BEER_SELF_TEST_NOTIFY_ADDR_CHANGE=1`), which pass locally. The serial loader build, source diagnostics, and
  `git diff --check` pass under the 6 GiB RAM / 1 GiB swap cap.
- Only the rebuilt `loader` was uploaded remotely. The previous remote loader was backed up before upload.
- Remote A/B result: both APIs resolve as real implementations and execute with valid outputs, but RE9 still reaches the
  same generated-code fault after `MFStartup`. Therefore these are valid generic compatibility fixes, not the remaining
  root cause. Log: `/tmp/beer-re9-notify.log`.
- The next observable pre-fault difference was a failed `CoCreateInstance` for CLSID
  `529a9e6b-6587-4f23-ab9e-9c7d683e3c50`, IID `aa80e801-2021-11d2-93e0-0060b067b86e`. Wine registry metadata identifies
  these as `CLSID_TF_ThreadMgr` and `IID_ITfThreadMgr`; no Wine implementation or export inventory was copied.

### RE9 Text Services and module-information contracts (2026-11-01)

- Added a process-local, 14-slot `ITfThreadMgr` implementation for the documented Text Services Framework COM class.
  It supports COM identity/refcounts, activation/deactivation, focus state, and conservative null/failure results for
  unsupported document/function-provider services. `CoCreateInstance` now returns this typed object only for
  `CLSID_TF_ThreadMgr`; unsupported interfaces still receive `E_NOINTERFACE` rather than a generic success object.
- Added a standalone TSF ABI/slot/lifetime test and integrated it into `make test-input`.
- The remote run also exposed repeated `K32GetModuleInformation` zero stubs immediately before the generated-code fault.
  Implemented the documented current-process `MODULEINFO` contract for the executable, loaded guest DLLs, and Beer-owned
  compatibility modules; invalid modules fail instead of returning success with untouched output.
- Only the rebuilt `loader` was uploaded remotely, with the previous binary backed up. Remote A/B result:
  `CoCreateInstance(TF_ThreadMgr)` now succeeds and both `K32GetModuleInformation` calls resolve as real functions, but
  RE9 still faults at the same relative generated-code location (the mapped base shifted from `0x2361f000` to
  `0x2361c000`, so RIP shifted from `0x2362f264` to `0x2362c264`; fault address remains `0x100`). These are valid generic
  Windows compatibility fixes, but neither is the remaining root cause. Log: `/tmp/beer-re9-tsf-moduleinfo.log`.

### RE9 OLEAUT32 ordinal consistency (2026-11-01)

- The pre-fault API trace exposed `OLEAUT32.dll!#2` being routed to a zero stub even though Beer already implemented the corresponding BSTR function, `SysAllocString`, by name. `GetProcAddress` had a private ordinal mapping, but static executable and guest-DLL import binding did not share it.
- Added one canonical OLEAUT32 ordinal mapping for the implemented BSTR surface (ordinals 2–7) and reused it from `GetProcAddress`, executable import binding, and guest-DLL import binding. Added `BEER_SELF_TEST_OLEAUT32_ORDINALS=1`; the capped serial build and self-test pass.
- Only the rebuilt `loader` was uploaded remotely; the previous remote loader was backed up. The RE9 trace now reports `[REAL] OLEAUT32.dll!#2` instead of `[STUB]`.
- In the observed call, ordinal 2 receives `SysAllocString(NULL)`. Returning NULL is the documented result, so the generated/manual-mapped fault remains at the same relative generated-code location (mapped base shifted; RIP `0x23625264`, fault address `0x100`). This is a real generic import-consistency correction but not the remaining root cause.
- Remote log: `/tmp/beer-re9-oleaut32.log`.

### RE9 provider metadata, registered messages, and keyboard-text contracts (2026-11-01)

- `CryptGetProvParam` now implements documented metadata queries for Beer's existing CryptoAPI provider. In particular,
  `PP_UNIQUE_CONTAINER` supports the normal two-pass size/data query and returns a stable process container name instead
  of leaving the caller's size/output untouched. The focused `BEER_SELF_TEST_CRYPT_PROV_PARAM=1` contract passes.
  The remote trace confirmed both query passes, but the callback-registered generated-code fault remained unchanged.
- `RegisterWindowMessageA/W` now uses a process-wide, case-sensitive A/W-shared namespace and returns stable IDs in
  Windows' `0xC000..0xFFFF` range. RE9/Streamline now receives nonzero IDs (`0xC000`, `0xC001`), but the generated-code
  fault remained at the same relative instruction with fault address `0x100`.
- The callback-backed function table is self-registered from inside the same anonymous generated mapping
  (`caller = generated base + 0x8944`, empty module name). The first fault therefore has not moved into ordinary RE9,
  BD12, or loader code; it remains within the package-generated runtime path.
- A later full A/B trace exposed two high-volume USER32 zero stubs before `MFStartup`: `ToUnicodeEx` and
  `GetKeyNameTextW`. Beer now implements conservative US-layout keyboard translation and common key-name lookup, with
  focused input tests. This is a generic USER32 correction and not a title-specific patch.
- The first remote run with those keyboard contracts did not reach the old generated fault. It progressed through BD12
  and display/input setup, then deliberately aborted with `Fatal D3D error (6, E_OUTOFMEMORY, 0x8007000e)` before
  `MFStartup`. This is a different, earlier failure boundary and needs a repeat run before causality is claimed. Remote
  logs: `/tmp/beer-re9-cryptprov2.log`, `/tmp/beer-re9-registermsg.log`, and `/tmp/beer-re9-keyboard.log`.

### RE9 VRAM-pressure retry (2026-11-01)

- Repeated the exact current remote loader after the other VRAM-heavy application was closed. The RTX 2070 SUPER had
  approximately 6.5 GiB free after the run (`1315 / 8192 MiB` used), and the launch remained inside the 6 GiB RAM /
  1 GiB swap scope.
- The earlier deliberate `Fatal D3D error (6, E_OUTOFMEMORY, 0x8007000e)` did not recur. RE9 completed Streamline,
  XeSS, BD12 feature setup, reserved-resource/command-signature creation, display enumeration, DirectInput, WMI, TSF,
  and `MFStartup`.
- The first failure returned to the established callback-registered package-generated region:
  `RIP=0x2362c264`, `FaultAddr=0x100`. This confirms the earlier E_OUTOFMEMORY boundary was caused by external VRAM
  pressure rather than the keyboard-text contract or a persistent Beer allocation regression.
- The failure has therefore not moved permanently into ordinary RE9/BD12 code; it remains at the package-generated
  runtime boundary. No runtime source or remote binary was changed for this retry.
- Remote log: `/tmp/beer-re9-vram-retry.log`.
### Steam API modes and the Steam session provider: usage (2026-11-01)
How a game's Steam API is answered. Set per game in the manager (Edit game → **Steam** → *Steam API*), or by hand with `BEER_STEAM_API_MODE` when running the loader directly.

| Manager choice | `BEER_STEAM_API_MODE` | What the game gets |
|---|---|---|
| Automatic (default) | `official` for Steam installs, unset otherwise | as below |
| Beer offline Steam | `compat` (also the default when unset) | Beer's built-in offline facade: a local SteamID (from `BEER_STEAM_ID`, the emulator files, or Beer's fixed user), local cloud saves in the prefix, ownership from the emulator files next to the game, no online services, `BLoggedOn` false |
| Your Steam session | `official` | Identity, ownership and tickets from the signed-in account, through the provider |
| Game's own Steam DLL | `guest` | The `steam_api64.dll` shipped with the game runs as a normal DLL |

Any other value stops the loader with `BEER_STEAM_API_MODE must be 'compat', 'guest' or 'official'`.

**App ID**
- `compat` and `guest`: from `steam_appid.txt` or `steam_settings/steam_appid.txt` next to the exe; otherwise from `SteamAppId`.
- `official`: `SteamAppId` comes first, so a local copy whose files name another app (for example 480) is checked for the game the user means; then the files. The emulator configuration files (`steam_emu.ini`, `steam_settings/*`) are ignored.
- The manager sets `SteamAppId` and `SteamGameId` from the install for Steam games, and from the optional *Steam App ID* field for local games.

**`official` requirements**
- The provider must be running and signed in. The manager starts it from the Steam tab, or run `./beer-steam serve` yourself.
- The account must own the app.

Otherwise `SteamAPI_Init` returns false, as on Windows without Steam, and the game shows its own error. The log line is `[STEAM] SteamAPI_Init failed: <reason>`.

**What `official` answers from the session**
- `SteamAPI_Init`;
- `ISteamUser::GetSteamID` and `BLoggedOn`;
- the persona name;
- `BIsSubscribedApp`, DLC ownership and `UserHasLicenseForApp`;
- `ISteamAppTicket::GetAppOwnershipTicketData`, the Steam-signed ticket;
- `RequestEncryptedAppTicket`/`GetEncryptedAppTicket`, Steam's encrypted ticket.

Everything else still uses the offline facade until it is implemented.

**Terminal use**
```sh
make beer-steam                 # build the provider
./beer-steam serve              # what the manager runs; socket $XDG_RUNTIME_DIR/beer/steam.sock
./beer-steam login <account>    # or login-qr; the session is stored in the keyring
./beer-steam status | library | logout
BEER_STEAM_API_MODE=official SteamAppId=<id> ./loader <game.exe>
```

**Added the same day:**
- `GetAuthSessionTicket`/`CancelAuthTicket`, delivered through the now-working broadcast callbacks. `BeginAuthSession` reports "invalid ticket", because other players' tickets are not validated.
- `BEER_WORKING_DIR=<dir>` overrides the starting current directory, which is otherwise the exe's folder. The manager sets it from a Steam launch option's working directory.
- Steam tab: **Version** (beta branches, with **Unlock** for password betas), **Change version…** and **Move to another folder…**.

Design and protocol details: `docs/steam-library-broker-design.md`. Provider log, when the manager started it: `~/.beer/logs/beer-steam.log`.

### Onimusha: Way of the Sword DEMO (app 3974650), official mode (2026-11-01)
- **Install:** downloaded and installed by the provider: 24.5 GB, 20,860 chunks, one depot.
- **Launch path:** the exe is wrapped in SteamStub (`steamdrmp.dll`). The stub reaches Steam through `steamclient64` and asks `ISteamAppTicket::GetAppOwnershipTicketData` for the signed ticket before the game calls `SteamAPI_Init`.
- **First run:** the official session was opened only in `SteamAPI_Init`, so the ticket was empty and the stub ended the process (`TerminateProcess(54)`).
- **Fix:** the session now opens on first use from any official-mode entry point (identity, ownership, tickets, `BLoggedOn`, persona), and `SteamAPI_Init` returns the same cached result. The session client no longer blames the provider when the session simply was not open yet.
- **Now:** the stub accepts the Steam-signed 178-byte ticket. Two first-chance SIGSEGVs inside `steamdrmp.dll` are handled by the stub itself. The game then initialises Streamline, BD12 creates a device on the Intel UHD 770, and RE Engine's own check reports "Unsupported graphics card. Please read the system requirements for details." followed by `ExitProcess(-1)`.
- **Status:** the same GPU-requirement stop as PRAGMATA and RE4, parked until the NVIDIA GPU returns.
- **Log:** `/tmp/beer-onimusha.log`.

### How games get the Visual C++ runtime (2026-11-01, open item)
Beer does not reimplement the VC++ runtime or the UCRT. It loads Microsoft's own DLLs as ordinary guest PE modules, found the way Windows finds them:

1. **The application folder first**, as Windows search order does. Many games ship the runtime privately; the Onimusha demo loads its own `msvcp140*`/`vcruntime140*`.
2. **Then the shared runtime directories:** `BEER_DLL_PATH` (colon-separated), defaulting to `~/.local/share/beer/runtime`. This is Beer's stand-in for what a VC++ redist install puts in System32.
   - On this PC it holds the Microsoft-signed `msvcp140*`, `vcruntime140*`, `concrt140`, `vccorlib140` and `ucrtbase`, all 14.36.32532, plus 41 `api-ms-win-*` forwarders.
   - The files are not in the repo (copied in on 2026-10-25); the loader only searches the folder. See `guest_dll_load` and the `BEER_DLL_PATH` comment in loader.c.
3. **Automatic pieces:**
   - Loading any `msvcp140*`/`vcruntime140*`/`concrt140` also loads `ucrtbase.dll` (the `bundled_runtime` check).
   - `api-ms-win-crt-*` imports resolve to `ucrtbase` (the API-set contract).
   - The layer underneath (kernel32, user32, ntdll) is Beer's own.

**Gaps:**
- A game that relies on the system runtime but needs exports newer than 14.36 fails with a missing export until newer DLLs are in the shared folder.
- Steam runs `_CommonRedist` installers (VC++, DirectX, .NET) on first launch. The provider skips shared redistributable depots (`depotfromapp`/`sharedinstall`) and runs no installers, so a Steam-installed game without a private copy depends on the shared folder.
- A fresh machine, Android included, starts with an empty shared folder. Local imports may work here only because this one is filled.

**Ideas for later:**
1. A manager pre-launch check: list the runtime DLLs the exe imports that are neither in its folder nor in the shared folders, and say what is missing.
2. The provider fetches Steam's redistributable depot and extracts the DLLs from the official installer into the shared folder. This puts Microsoft binaries on disk for the user, so it needs the user's decision first.

### Chained Together root launcher; generic Windows contracts (2026-11-01)
Launched with the user's command: `run.sh "/mnt/FE5007855007443D/Games/Chained Together/ChainedTogether.exe"`, with the Steam runtime's vkd3d-shader. Default `compat` Steam mode.

1. **VC++ runtime prerequisite.** Unreal's bootstrap launcher showed "The following component(s) are required: Microsoft Visual C++ Runtime" and exited 9002.
   - **Fix:** `HKLM\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64` is now published the way the redistributable installer writes it (`Installed`, `Version`, `Major`/`Minor`/`Bld`/`Rbld`).
   - This happens **only** when the shared runtime directories (`BEER_DLL_PATH`, default `~/.local/share/beer/runtime`) actually hold `vcruntime140.dll`, `vcruntime140_1.dll` and `msvcp140.dll`. The version is read from vcruntime140's own `VS_FIXEDFILEINFO`. Without those files the key stays absent.
   - The registry value table is now bounds-checked; its capacity went from 40 to 96.
2. **Guest command line.** The executable is now always quoted (`"<exe>"`), even with no arguments, as Explorer and Steam start programs. Before, `GetCommandLine` returned the bare path, and the launcher split its own path at the space in "Chained Together".
3. **`CreateProcess(bInheritHandles=TRUE)`.** On Windows this copies only handles marked inheritable. Beer now tracks whether any handle may be inheritable:
   - `SECURITY_ATTRIBUTES.bInheritHandle` on event, mutex, semaphore, timer, file, pipe, file-mapping and thread creation;
   - `DuplicateHandle(bInheritHandle)`;
   - `SetHandleInformation(HANDLE_FLAG_INHERIT)`.

   The call is refused (as before) only while such a handle exists or `STARTF_USESTDHANDLES` is set; otherwise the child starts normally.
4. **Named events.** `CreateEventA/W/ExW` register their names; `OpenEventA/W` find them (`ERROR_FILE_NOT_FOUND` otherwise); a repeated create returns the existing event with `ERROR_ALREADY_EXISTS`. Names are dropped when the event is freed. Cross-process sharing is not supported and is reported as "not found". SteamStub (`stubdrm64.dll`) in the shipping exe called `OpenEventA` through a null pointer before this.
5. **New kernel32/psapi entry points:**
   - `K32GetModuleInformation`/`GetModuleInformation`: base, image size and entry point from the module's own PE headers; only the executable, guest DLLs and Beer's system modules are accepted.
   - `K32GetProcessMemoryInfo`/`GetProcessMemoryInfo`, from `/proc/self`.
   - `VerifyVersionInfoA`, via the W version.
   - `GlobalMemoryStatus`, via the Ex version.
   - `AppPolicyGetProcessTerminationMethod`, which reports ExitProcess.
   - `Heap32ListFirst/Next` and `Heap32First/Next`: no heap lists are recorded, so they report no entries.
   - `ReadConsoleInputA/W`, `PeekConsoleInputA/W`, `GetNumberOfConsoleInputEvents` and `FlushConsoleInputBuffer`: no console is attached, so they fail with `ERROR_INVALID_HANDLE`, as `ReadConsoleW` does.
6. **shell32 compatibility exports.** The functions Beer implements (`SHGetFolderPath*`, `SHGetSpecialFolderPath*`, `SHGetKnownFolderPath`, `ShellExecute*`, `SHCreateDirectoryExW`, `CommandLineToArgvW`) are now in `g_compat_module_exports`, so code that walks shell32's export table finds them.

**Result:**
- The launcher starts `ChainedTogether-Win64-Shipping.exe ChainedTogether`.
- The shipping image reaches BD11 on the Intel UHD 770.
- It requests `SteamMatchMaking009` and `SteamMatchMakingServers002`, which Beer does not implement in any mode.
- It then stalls with no window and no presents. The cause of the stall is not isolated.

**Still open:**
- `onlinefix64.dll` still rejects `DLL_PROCESS_ATTACH`. Its latest report is "ordinal 10 could not be located in WS2_32.dll" (`ioctlsocket`): Beer's compatibility export tables number exports by sort order, not by the DLL's real ordinals. That is a generic gap, not yet fixed.
- OnlineFix decrypts its import names one at a time, so the full list of what it wants cannot be read from memory.

Logs: `/tmp/beer-chained-root{,2..8}.log`.

### FH6: ntdll!KiUserExceptionDispatcher added (2026-11-01, user-approved x86-64 stub)
- **Step A, the stub.** [platform/win32_ki_dispatcher.h](platform/win32_ki_dispatcher.h) emits a 31-byte x86-64 stub as the `KiUserExceptionDispatcher` export of Beer's ntdll:
  ```
  cld
  lea  rcx, [rsp+0x4F0]
  mov  rdx, rsp
  mov  rax, <BeerKiUserExceptionDispatch thunk>
  call rax
  mov  rcx, rsp
  xor  edx, edx
  call rax
  ```
  - It is entered as Windows does: RSP at the CONTEXT, the EXCEPTION_RECORD 0x4F0 bytes above it, no return address.
  - `BeerKiUserExceptionDispatch` (C) runs vectored handlers, then frame-based SEH (`beer_seh_dispatch`), then the top-level filter. It returns the `RtlRestoreContext` entry, or ends the process with the exception code when nothing handles it.
  - The resume step is a `call`, not a `jmp`, so the callee gets normal entry alignment. The test found this: with `jmp`, the callee faulted on its aligned stack stores.
  - `make test-ki-dispatcher` executes the stub with a Windows-style entry state (optimised and ASan+UBSan builds).
- **Step B, delivery through a hooked stub.** `beer_dispatch_signal_to_ki_hook`:
  - Applies only when the stub's bytes differ from what was emitted (a hook was installed), and only to faults in guest code on a guest stack.
  - Builds the CONTEXT, the EXCEPTION_RECORD (at +0x4F0) and a machine frame on the faulting stack, then resumes the thread at the entry.
  - Unhooked processes keep the existing signal-handler dispatch.
  - It runs before vectored dispatch, as on Windows, where the hook sees exceptions first.
- **FH6 result:**
  - The export exists and the guest finds it: RBX holds the stub address `0xfef61ce0` at the fault.
  - The stub is still **unmodified** at the first fault (`BEER_EXCEPTION_DIAGNOSTICS=1` prints the hook state then), so FH6 never installs its hook.
  - The fault is at main RVA `0x535f2d8` inside still-encrypted code: the in-memory bytes equal the on-disk bytes (`lret 0xe5f8`). FH6 evidently decrypts code from its exception hook.
- **Hypothesis (not established):** FH6 inspects the stub's instructions (the earlier notes saw the caller read instruction bytes once it has a pointer), for example to find Windows' `call RtlDispatchException`, and does not hook ours.
- **Next:** run FH6 with `BEER_HWWATCH=0xfef61ce0,...` (a new diagnostic data watchpoint: it logs the code and registers around each access) and see exactly what it reads. Any change to the stub's layout needs the user's decision first.
- **Diagnostics added:** `BEER_HWWATCH=<addr>[,...]` read/write watchpoints, and the hook state at the first fault under `BEER_EXCEPTION_DIAGNOSTICS`.

Logs: `/tmp/beer-fh6-ki.log`, `/tmp/beer-fh6-kib.log`, `/tmp/beer-fh6-kic.log`, `/tmp/beer-fh6-ki2.log` (registers and code at the fault).

### Missing-export NULLs: Windows APIs implemented so PRAGMATA and RE4 keep their GPU-check boundary (2026-11-01)
**Trigger.** An uncommitted change from another agent removed `GetProcAddress`'s "failing stub (system export not implemented)" fallback. Absent exports now return NULL with `ERROR_PROC_NOT_FOUND`, as on Windows. That is correct and was kept, but code that calls documented Windows APIs without checking began calling NULL:
- **PRAGMATA:** the `voices38.v38` protector, at `ZwGetContextThread`.
- **RE4:** its Delphi-style launcher, at the uxtheme API; then its `steam_api64.dll` wrapper refused `DLL_PROCESS_ATTACH` at `AttachConsole` (it looks up 53 functions while initialising).

The fix is to implement the APIs, each reporting what Beer's environment really provides.

- **Native thread context:** `NtGetContextThread`/`NtSetContextThread` (and the `Zw` aliases).
  - Only the CONTEXT_DEBUG_REGISTERS part is supported: Get reports them clear (Beer arms no breakpoints for the guest), and Set accepts only clearing them.
  - Other parts return `STATUS_NOT_SUPPORTED`.
- **uxtheme, as with visual styles off (`platform/win32_uxtheme.inc`):**
  - `IsAppThemed`/`IsThemeActive`/`IsCompositionActive` return FALSE, and `OpenThemeData*` returns NULL.
  - Theme-handle functions return `E_HANDLE`.
  - `GetThemeSys*` with no theme answers from `GetSysColor`/`GetSysColorBrush`/`GetSystemMetrics`.
  - Buffered painting fails, except `BufferedPaintInit`/`UnInit`.
  - All 73 functions the launcher requests are covered.
- **Console management, with no console attached:**
  - `AttachConsole`, `SetConsoleMode`, `SetConsoleTitleA/W`, `GetConsoleScreenBufferInfo` and `WriteConsoleA/W` fail with `ERROR_INVALID_HANDLE`.
  - `AllocConsole` returns `ERROR_NOT_SUPPORTED`; `FreeConsole` fails because nothing is attached.
  - `GetConsoleWindow` returns NULL; `SetConsoleCtrlHandler` succeeds, and the handler is never called.
- **kernel32:**
  - `SetThreadExecutionState` fails (Beer does not control power management).
  - `IsWow64Process` returns FALSE.
  - `CopyFileExW` uses CopyFile semantics plus the cancel flag.
  - `EnumResourceNamesA/W` walks the PE resource directory (in `win32_resource.c`).
  - `CoTaskMemAlloc`/`CoTaskMemRealloc` use the host heap, as `CoTaskMemFree` does.
  - `GetNumaNodeProcessorMaskEx`: node 0 holds all CPUs.
- **advapi32:** `RegQueryInfoKeyA/W` and `RegEnumKeyExA/W`, from Beer's registry. Subkeys are derived from the stored value paths; names are lower-cased.
- **user32:**
  - `GetClassInfoExA/W` and `GetClassInfoA/W` answer from a new class table filled by every `RegisterClass*`. Unknown classes, including system control classes Beer does not provide, report `ERROR_CLASS_DOES_NOT_EXIST`. The old `GetClassInfoA/W` stubs were removed.
  - `GetClipCursor`: `ClipCursor` now remembers its rectangle; when the cursor is not confined, the whole screen is reported.
  - `GetMessageTime`/`GetMessagePos` report the last message this thread retrieved. `GetQueueStatus` reports the QS_* classes queued for the thread (the "new" word equals the "present" word).
  - `RegisterWindowMessageA/W` and `RegisterClipboardFormatA/W` share one case-insensitive name table (0xC000+). The old `RegisterClipboardFormatA` stub was removed.
  - `ToUnicode` and `GetKeyNameTextA/W` use the US layout.
  - `AttachThreadInput` succeeds (Beer has one input state).
  - `ChangeDisplaySettingsExW`: restoring the registry mode succeeds; any mode change fails.
  - No menus, dialog templates, layered effects or mouse tracking exist, so `CheckMenuItem`, `InsertMenuW`, `TrackPopupMenu`, `DialogBoxIndirectParamW`, `EndDialog`, `GetDlgItem`, `SetLayeredWindowAttributes`, `TrackMouseEvent` and `CreateIconFromResource` fail with the documented values.
  - `GetClipboardSequenceNumber` returns 0 (no clipboard access); `GetRawInputBuffer` returns an empty buffer.
- **gdi32:**
  - `CreateDCW("DISPLAY")` returns the screen DC; other devices fail.
  - No OpenGL pixel formats exist (`Describe/Get/SetPixelFormat` fail).
  - `GetICMProfileW` reports no profile.
- **imm32:** no IME, so `ImmGetContext` returns NULL, and the composition and candidate calls fail.
- **ole32:**
  - `RegisterDragDrop`/`RevokeDragDrop` hold and release the target's reference; with no drag sources it never receives a drop.
  - `ReleaseStgMedium` frees the medium by its TYMED, or releases `pUnkForRelease`.
- **Others:**
  - `SetupDiGetDeviceInstanceIdA` returns `ERROR_NO_SUCH_DEVINST` (enumeration yields no devices).
  - `Shell_NotifyIconW` fails (no notification area).
  - `HidP_GetCaps` reports invalid preparsed data (no HID devices).
- **Build fix:** `typedef int16_t s16` was added for the other agent's `WinHostEnt` (Winsock `hostent` short fields), whose unfinished edit did not compile.

**Verified:**
- PRAGMATA: BD12 ready, then "Unsupported graphics card" (no crash).
- RE4: launcher, then window, then BD12 ready, then `FatalAppExitW` "Your GPU was not supported".
- RE8: 75-second gate, no crash or fatal.

Logs: `/tmp/beer-prag-final.log`, `/tmp/beer-re4-recheck8.log`, `/tmp/beer-re8-final.log`.

### Chained Together — sparse system exports and USER32 checkpoint (2026-11-01, paused)

Work continued from the user-restored compatibility baseline and was kept incremental. The synthetic `WS2_32.dll` PE now derives its implemented legacy ordinal surface from the canonical ordinal resolver instead of a second drifting name list. The sparse function table reserves enough entries through public ordinal 151, so it no longer overlaps and corrupts the adjacent export-name table. Real, implementation-backed contracts added or exposed during this sequence include `select`, `send`, `shutdown`, `htonl`/`htons`/`ntohl`/`ntohs`, `gethostbyaddr`/`gethostbyname`, `getservbyname`, `WSAIoctl`, and `__WSAFDIsSet`. Missing named-dispatch registrations for `send` and host lookup were corrected. No game-specific ordinal rule was added.

`WLDAP32.dll` now has a compatibility-module identity before dependent DLL process attach, with public ordinal 27 (`ldap_next_entry`) represented in its sparse PE export table. Beer has no LDAP backend, so that pointer API conservatively returns the documented end-of-enumeration value rather than false data. The next dependency, `GetUserObjectInformationW`, now has a minimal USER32 desktop/window-station contract: stable pseudo handles for `WinSta0` and `Default`, correct `UOI_NAME` required-size/buffer behavior, and errors for unsupported indices or invalid handles.

Validation on the exact final binary:
- Serial loader build passes under `MemoryMax=6G`, `MemoryHigh=5500M`, `MemorySwapMax=1G`.
- Kernel32 and filesystem-policy focused tests pass; source/Markdown diagnostics and `git diff --check` pass.
- The normal `ChainedTogether.exe` launcher starts the shipping child. The WLDAP ordinal-27 error is gone. `onlinefix64.dll` now reaches a later missing `USER32!MessageBoxA` contract and rejects `DLL_PROCESS_ATTACH`; Beer nevertheless continues to Steam initialization and ready BD12/BD11 devices. This continuation is not proof that the dependency initialized successfully. The next task is to implement/publish truthful `MessageBoxA` parity with the existing dialog path, then retest the dependency attach result—without broad export additions.
- RE8 passed the mandatory 75-second compatibility gate on this exact binary: ready BD12 and BD11 devices, repeated 1920x1080/2560x1440 Vulkan swapchains, media/audio initialization, no fatal loader error, and termination only by the external bound.

Risks and handoff notes:
- Shared synthetic PE/export changes can affect every executable. Continue one documented contract at a time and repeat RE8 (plus RE4 when practical) before retention.
- The broader native-loader suite still has a separately known `CreateProcess` expectation/history; do not weaken unrelated assertions to make Winsock/WLDAP work pass.
- `GetUserObjectInformationW` currently implements only `UOI_NAME`; expand only when a trace proves another documented index is needed.
- No title name, app ID, hash, RVA, guest patch, entitlement fabrication, or protection bypass was introduced.

Logs: `/tmp/beer-ct-userobject-final.log`, `/tmp/beer-re8-after-ct-userobject.log`.

### Chained Together — onlinefix64 attach succeeds after sparse WLDAP completion (2026-11-01)

Continued incrementally from the user-restored compatibility baseline. No title name, app ID, executable hash/RVA, guest patch, entitlement fabrication, or bulk foreign export inventory was added. An external Windows-compatible runtime was used only to identify individual documented public ordinal names after each fresh hard-error trace.

Retained generic WLDAP32 offline contracts now include the sparse public ordinals required by the dependency: `ldap_msgfree` (41), `ldap_result` (50), `ldap_simple_bind_s` (60), and `ldap_set_option` (211), in addition to the previously implemented empty-result/enumeration and cleanup functions. Beer has no LDAP session or transport backend, so these functions return truthful empty/error results rather than fabricating a connected directory service. Each ordinal is wired consistently through the canonical resolver, named implementation table, compatibility-module manifest, sparse PE export table, guest-DLL import binding, and native-loader contract assertions.

Validation on the exact final binary:
- Serial capped build passes with `MemoryMax=6G`, `MemoryHigh=5500M`, and `MemorySwapMax=1G`.
- `make -o test-native-loader test-input` passes all focused CPU-side tests.
- Source diagnostics and `git diff --check` pass.
- The normal `ChainedTogether.exe` launcher starts the shipping child. `onlinefix64.dll` now returns `TRUE` from `DLL_PROCESS_ATTACH`; `SteamAPI_Init` reports that the application-local module loaded successfully. No further missing-ordinal or hard-error line appeared during the 150-second bounded run.
- RE8 passed its mandatory 75-second regression gate on this exact build: BD12 and BD11 became ready, repeated Vulkan swapchains were created/presented, no fatal/device-loss line appeared, and termination was only by the external timeout.

Do not broaden WLDAP preemptively. Add another documented contract only if a fresh trace proves it is required. Logs: `/tmp/beer-ct-wldap211.log`, `/tmp/beer-re8-after-ct-wldap.log`, `/tmp/beer-ct-wldap60-tests.log`.

### BEER_FAKE_CAPS testing switch (2026-11-02)

- `BEER_FAKE_CAPS=1` makes D3D12, D3D11 and DXGI capability queries report supported. Using a feature Beer does not
  back then does nothing. This is for finding which capability check stops a title, never for normal play. The switch
  lives in `graphics/beer_fake_caps.h`, uses one process-wide state, and prints a single `[CAPS]` notice.
- **D3D12 (`bd12_com.c` `fake_feature`).**
  - OPTIONS through OPTIONS16 report their top tiers.
  - Feature level is up to 12_2, root signature up to 1.2, and the requested shader model is kept.
  - Format support is all bits; MSAA quality is 1.
  - Raytracing state objects are inert when raytracing is not backed; acceleration-structure prebuild sizes are
    64 KiB.
  - ID3D12GraphicsCommandList5/6 are exposed. Their VRS and DispatchMesh methods are no-ops, and mesh pipelines are
    inert.
- **D3D11 (`bd11_obj.c`, `loader.c`).**
  - CheckFeatureSupport, format support and MSAA quality report supported.
  - D3D11CreateDevice grants the highest requested level up to 12_1. ID3D11Device::GetFeatureLevel returns that same
    level.
- **DXGI (`loader.c`, `bd12_com.c`).**
  - Tearing support reports TRUE; swap chains already ignore the tearing flags.
  - Overlays, overlay and color-space support, and hardware composition report supported.
  - IDXGIOutput6::GetDesc1 describes an HDR10 display: 10 bpc, ST.2084/BT.2020, 1000 nits.
  - Swap chains accept every color space; presentation stays SDR.
- **Stays false on purpose.** These features have no entry point in Beer, so a "supported" answer would send the title
  to a missing method instead of a no-op:
  - ID3D12Device10+ / List7+: enhanced barriers, relaxed casting, GPU upload heaps, work graphs.
  - The D3D11 features that need Context1/2: ClearView, Discard, constant-buffer offsets, tiled resources.
- **Checks.** Sekiro (D3D11) and RE8 (D3D12) start and present identically with the switch off and on, with no crash.
  - With it off, no notice is printed and every answer is unchanged.
  - Logs: `/tmp/beer-caps-sekiro-{0,1}.log`, `/tmp/beer-caps-re8-{0,1}.log`.
  - `make test-input`, `test-steam` and `test-ki-dispatcher` pass (after the merge of main into RE9Compat).

### Shader model 6.6 cost, bindless mirror replay, RE8 display modes (2026-11-02)

- **SM 6.6 is costly in RE8.**
  - When BD12 reports SM 6.6, RE8 switches to its DXIL shader set. Those shaders are bindless, so the 1,000,000-slot
    heap mirror is needed.
  - Measured over the first 75 s: 2.57 GiB anon+swap at SM 6.6, versus 1.65 GiB with
    `BEER_D3D12_SHADER_MODEL=5.1` (the same as main).
  - The new manager switch "Limit D3D12 to shader model 5.1" sets that variable. The default stays the highest
    supported model, so titles that need SM 6 still start.
- **Bindless mirror: descriptors written earlier are now replayed.**
  - The first bindless draw creates the mirror (`bd12_mirror_prepare`), and descriptors written before that were
    lost, so shaders read empty slots.
  - The mirror now copies the whole heap in once when it is created. `write_range` skips every slot whose image or
    buffer is gone (live set + serial), which was the reason replay had been avoided.
  - Creating the mirror together with the heap instead made RE8's loading far slower: 1 DXIL shader translated in
    75 s, against 173 with lazy creation plus replay.
- **XMM6-XMM15 clobbered by loader.c COM methods.**
  - loader.c is built with `-mno-sse`, so its ms_abi methods cannot preserve the Windows nonvolatile XMM registers.
    The libc and X11 calls inside them overwrite those registers.
  - RE8 kept its display-mode filter bounds in XMM6/7 across `IDXGIOutput::GetDisplayModeList`. It got zero back,
    filtered out every mode, and crashed indexing the empty list.
  - The DXGI factory, adapter and output vtables now go through the dispatch trampoline (`beer_guest_com_vtable`),
    which saves XMM6-XMM15 the way an import call does. AddRef/Release stay direct.
  - Other loader-side COM objects (DirectInput, audio, MF) likely need the same treatment; not done yet.
- **Swap-chain output and monitor handle.**
  - `IDXGISwapChain::GetContainingOutput` (BD12 and BD11) returned `DXGI_ERROR_NOT_FOUND`. RE8's Borderless and
    FullScreen modes then fell back to a captioned window. It now returns the loader's DXGI output, and so does
    `GetFullscreenState`'s target when the swap chain is fullscreen.
  - `DXGI_OUTPUT_DESC.Monitor` now reports the same HMONITOR as MonitorFromWindow and EnumDisplayMonitors
    (0xD0000002 instead of 0x10001).
- **Still open: RE8 Borderless and FullScreen revert to `WindowMode=Normal`.**
  - The game's display-state function (`0x144bc6560`) merges its initial dirty flags (3) on the first check after
    the window mode is applied. Its caller (`0x1449e85d5`) then calls `SetWindowMode(0)`.
  - Next step: find what Windows does differently at that first check. The order of window-mode application and the
    first display check is the suspect.
  - RE8's `config.ini` was restored after every test (backup: scratchpad `re8-config.ini.orig`).
- Diagnostics: `BEER_WINDOW_DIAGNOSTICS` now logs GWL_STYLE changes with the guest caller.

### RE9 NVAPI committed-resource bridge (2026-11-03)

- Identified public NVAPI query ID `0x027E98AE` from NVIDIA's published `nvapi.h` as
  `NvAPI_D3D12_CreateCommittedResource`. Beer now exposes a strict adapter over the existing
  `ID3D12Device::CreateCommittedResource` vtable slot rather than copying a foreign NVAPI implementation.
- Ordinary resources are delegated to BD12. NVIDIA-specific HTEX / CPU-visible-video-memory flags return
  `NVAPI_NOT_SUPPORTED`; malformed params return the documented argument/version failures. The capability-query
  form (`ppvResource == NULL`) initializes `pSupported` without creating/leaking a resource.
- The existing NVAPI self-test now covers unsupported flags, capability probing, and real forwarding through a
  fake D3D12 device vtable. Serial build, NVAPI self-test, CLI smoke tests, diagnostics, and `git diff --check` pass.
- Only the rebuilt `loader` was uploaded to the remote host (SHA-256
  `4325dd10a69cc8346d8cfec69aa6e9b8ce81d28199f8acaeee93b594644c5006`); the previous remote binary was backed up.
- Runtime A/B remains pending: the remote desktop currently has no active user Xwayland/Wayland compositor
  (`/tmp/.X11-unix` contains only GDM sockets owned by `gdm-greeter`), so an RE9 launch would block before graphics
  and would not evaluate this NVAPI contract. VRAM is otherwise free (~7.5 GiB). Do not infer runtime progress until
  the graphical session is restored.

### RE9 NVAPI committed-resource/display A/B (2026-11-03)

- Restored graphical-session testing on the remote RTX 2070 SUPER (`DISPLAY=:0`, current Mutter Xauthority); VRAM was
  free and no stale RE9 process was active.
- `NvAPI_D3D12_CreateCommittedResource` (`0x027E98AE`) is now proven to be called three times. Runtime arguments use
  `NV_RESOURCE_PARAMS_V1::NVResourceFlags = CPUVISIBLE_VIDMEM (2)`. Beer now treats that documented bit as an
  allocation-placement hint and delegates to ordinary BD12 committed-resource creation; HTEX and unknown flag bits
  remain unsupported. Focused self-tests cover unsupported HTEX, capability probing and delegated creation.
- Identified `0xAE457190` from NVIDIA's public `nvapi.h` as `NvAPI_DISP_GetDisplayIdByDisplayName`, not a guessed
  interface. Beer now maps its single active Windows display (`\\.\DISPLAY1`) to opaque display id 1 and rejects
  unknown display names. The NVAPI self-test covers both outcomes.
- Both interfaces are now served in the remote binary (SHA-256
  `9a7fc1e4f0d0b111c84ed6b46f1594d8f6463c9fe16ef3ffe4e7efc82e3c37b1`). The prior remote binary was backed up.
- Result: RE9 still reaches the same package-generated/manual-mapped crash dialog after MF startup. The run exits
  normally through its crash reporter (`RC=0`); no NVAPI interface-0xAE457190 failure remains. These are valid generic
  NVAPI corrections but are not the root cause of the generated-region fault.
- Remote log: `/tmp/beer-re9-nvapi-display.log`.

### RE9 on the local Intel UHD 770 (2026-11-04)

- Install: `/mnt/FE5007855007443D/Games/Resident Evil Requiem` (the `re9` folder next to it holds only the installer).
- RE9 runs through the TLS callbacks, Streamline, BD12, DXGI, DirectInput, WMI, TSF and `MFStartup`.
- **Failure.** RE9 then shows its own "An unhandled exception occurred" dialog. The SIGSEGV at `0x2362x264` (FA 0x100)
  that the earlier notes describe happens after that dialog, in the crash-report path.
- **The first fault** (`BEER_EXCEPTION_DIAGNOSTICS=1`):
  - A write to 0x100 inside a runtime-generated module (base about 0x23615000).
  - The module registered its own unwind handler; the handler declines the exception.
  - The faulting routine is a square-and-multiply modular exponentiation. It stores its result through `[r12+8]`.
  - Its caller (generated `+0x17d926`) runs one protected computation. Depending on the result (a compare against a
    function address in the module), it passes a struct whose field +8 is the constant 0x100.
  - That looks like a deliberate crash after a failed integrity check.
  - Inputs and register values are identical in every run, so a constant answer differs from Windows.
- **Ruled out:**
  - `BEER_SHORT_NT_STUBS=1`, `BEER_ASLR=1`, `BEER_STEAM_API_MODE=guest`: same fault, same registers.
  - `BEER_TOPDOWN_VM=1`: fails earlier, in TLS callback[2], so bottom-up placement is required.
  - The stubs fixed below.
  - Wine 10 on this machine is no help as a reference: it stops at Streamline about 25 s in.
- **Fixed generic gaps** (the calls used to "succeed" without writing their outputs):
  - `StringFromGUID2`.
  - `CM_Get_Device_ID_List_Size{W,A}` / `CM_Get_Device_ID_List{W,A}`: an empty, properly terminated list, consistent
    with Beer's root-only device tree. Intel XeSS enumerates the display class with them.
- `BEER_API_TRACE` breaks C++ exception unwinding in RE9 (an XeSS C++ throw then goes unhandled), as it did in
  Chained Together. Don't use it for RE9 runs.

### RE9 against plain Wine (2026-11-04, later)

- **Wine is a working reference.** Plain `wine ./re9.exe` (default `~/.wine`, which has vkd3d-proton) passes
  Beer's failure point and renders. Under the 6 GiB cap it is OOM-killed after about 2 minutes. A fresh prefix
  without vkd3d-proton stalls at Streamline.
- **Debugging Wine.** `ptrace_scope=1` blocks attaching. Run gdb as the parent of
  `/usr/lib/x86_64-linux-gnu/wine/wine ./re9.exe` in all-stop mode with a pending `break vkCreateDevice`. Then
  search memory for the compare bytes `488d05379ae8fff548f7c6910435f149390424`: the module layout is identical,
  with the compare at base+0x17c899.
- **Fixed, generic: the initial thread's registers.** `beer_guest_enter` now enters the exe as Windows does:
  RCX = PEB, and RBX/RBP/RSI/RDI/R12-R15 zeroed. RBP used to carry Beer's host `main()` frame (0x7fffffffe3a0) into
  the guest. The entry ABI test covers it.
- **The difference that remains.**
  - At the compare, `r15` is 0x5acbfd under Wine and 0xf9f54d / 0xfbf54d under Beer. The value moves with the
    module base, so it is computed, probably from addresses.
  - It is XOR-encoded into the second protected call's struct. That call then reaches the modular-exponentiation
    routine that stores through 0x100; under Wine it never does.
  - Stack layout also differs: Wine's main stack top is about 0x420000, because RE9's `SizeOfStackReserve` is
    4 MiB. Beer always reserves 16 MiB (0x10000-0x1011000) and places the entry RSP 2 MiB below the top.
- **Tried and reverted:** sizing the main stack from `SizeOfStackReserve`. With the entry frame still 2 MiB below
  the top, RE9 failed earlier, in its startup code.
- **Next step:** size the stack from the exe and put the entry RSP just below the top, as on Windows (Wine's is
  about top-0x60). Then rerun the `r15` comparison.

### Windows-shaped initial stack, display device list (2026-11-04, evening)

- **Initial thread stack (generic).**
  - The reservation is now the exe's `SizeOfStackReserve`, rounded to 64 KiB with a 1 MiB floor. It used to be a
    fixed 16 MiB.
  - The guard page lies inside the reservation, so TEB `StackBase` = base + reservation.
  - Beer first reserves the lowest 64 KiB granule, where Windows and Wine map NLS data, so the stack starts at
    0x20000.
  - The entry RSP is `StackBase`-0x88, as on Windows. It used to be 2 MiB below the top. One headroom page above
    `StackBase` holds Beer's synthetic entry frame.
  - RE9 now has exactly Wine's layout: 0x20000-0x420000, entry RSP 0x41ff78. At the protection compare, rbp, rsp,
    r12, r14 and r15 (0x5acbfd) all match Wine.
  - With the stack at 0x10000, TLS callback[2] fails. `BEER_GUEST_STACK_16M=1` restores the old layout.
  - Checked: Sekiro (1 MiB reserve), RE8 and Chained Together run and render.
- **Display-class device list.**
  - `CM_Get_Device_ID_List{,_Size}{W,A}` now list the rendering GPU (`PCI\VEN_..&DEV_..&SUBSYS_00000000&REV_..\3&BEER&0&10`)
    for the display class filter and for unfiltered requests; other filters get an empty list.
  - The empty list from this morning crashed Chained Together: it dereferences the first display-class entry
    unchecked. `CM_Locate_DevNodeW` still answers `CR_NO_SUCH_DEVNODE` for that ID, and the game handles it.
  - Also implemented `CM_MapCrToWin32Err` (documented mappings, otherwise the caller's default) and
    `CM_Get_DevNode_PropertyW` (root has no properties; other devnodes are invalid). Both were success-returning
    stubs.
  - `BEER_CFGMGR_DIAGNOSTICS` now logs the W calls with their guest caller.
- **RE9 still open.**
  - Even with the identical stack state and an identical struct passed to the second protected call (module
    base+0xfdcc), Beer reaches the store through 0x100 and Wine doesn't. That call's path therefore depends on other
    state.
  - Single-stepping showed the path calls `GetLastError` (kernelbase) within 86 instructions.
  - Next: a reliable step-and-skip-calls tracer, run in both Beer and Wine, to find the first diverging instruction
    or API result. In gdb Python commands, `continue`/`advance` didn't resume reliably; consider a gdb `Breakpoint`
    subclass with `stop()` returning False plus recorded events.

### RE9 protection: SetLastError RAX, SEH in registered dynamic code, direct guest resume, thread stacks, TLS indexes (2026-11-04, night)

Method: hardware-breakpoint fingerprints (`GetLastError` hits with RCX and return address) and single-step traces
(module- or exe-relative offsets plus registers), run in Beer and in plain Wine (`~/.wine`, gdb as the parent of
`/usr/lib/x86_64-linux-gnu/wine/wine`), then diffed. The scripts were in the scratchpad (`tools/trace2.py`).

All fixes below are generic Windows behaviour.

- **`SetLastError` returns the TEB in RAX.** Windows' implementation loads `gs:[0x30]` and stores to TEB+0x68, and
  Wine matches. RE9's protection consumes that RAX. Beer also mirrors the value into TEB+0x68 now.
- **Language handlers in registered dynamic code.**
  - `beer_seh_executable` accepted only image, guest-DLL and trampoline addresses, so the dispatcher computed the
    handler of RE9's runtime-generated module and then refused to call it.
  - It now also accepts ranges registered with `RtlAddFunctionTable` / `RtlInstallFunctionTableCallback`
    (`beer_dynamic_function_table_covers`).
  - The protection's deliberate write to 0x100 is now caught by its own handler, as under Wine.
- **Direct guest resume from `RtlUnwind` (and longjmp across stacks).** The handler calls `RtlUnwindEx` from Beer's
  fault-signal handler. `beer_prepare_direct_guest_resume` now does what the trampoline's return does:
  - restore the guest TEB stack bounds;
  - clear SavedGuestRsp, `g_delivering_vectored_exception` and the dispatch context;
  - unblock SIGSEGV, SIGBUS, SIGILL, SIGFPE and SIGTRAP;
  - set the syscall selector back to guest.

  Before, the next deliberate fault killed the process (SIGSEGV still blocked) or was refused dispatch. Six of
  RE9's deliberate faults are now handled.
- **Guest threads have Windows-shaped stacks.**
  - The bottom-up reservation is the guest stack only. The pthread runs on its own glibc stack, so glibc's thread
    descriptor and TLS are no longer at the top of guest memory.
  - `beer_call_thread_entry` switches to the guest stack and enters with RSP = StackBase-0x88, RCX = argument and the
    nonvolatile registers zeroed.
  - The thread-attach notifications (DllMain, TLS callbacks) run on the guest stack at StackBase-0x800
    (`beer_call_on_guest_stack`).
  - `BEER_THREAD_STACK_LEGACY=1` restores the old layout.
- **Static TLS indexes are numbered like Windows.** The exe is 0, and modules with a TLS directory take 1, 2, 3, ...
  in setup order (`beer_static_tls_next_slot`). Before, the index was the DLL's ordinal among all guest DLLs (RE9:
  10, 11, 12, 14).
- **Executable thread-attach TLS callbacks** (still opt-in, `BEER_EXE_THREAD_TLS=1`) are called through
  `beer_call_init_routine`, with Wine's entry state: RAX = address of the callback's AddressOfCallBacks slot,
  R10 = the callback, nonvolatile registers zeroed.
- **Checked:** Sekiro, RE8 and Chained Together render with no fatals. `test-input`, `test-steam` and
  `test-ki-dispatcher` pass. aarch64 loader.c errors are unchanged (25 = committed).
- **RE9, current boundary.**
  - Default (exe thread TLS callbacks off): a worker thread's protected routine
    (call 0x15a4d69b3 -> ... -> 0x15e3487c6) reads a thread-local variable from the exe's TLS block. It is set under
    Wine but zero under Beer, so the routine dereferences NULL.
  - Under Wine the exe's thread-attach TLS callbacks run for every thread and presumably set it.
  - With `BEER_EXE_THREAD_TLS=1`, the first thread-attach callback (0x156f21780, edx=2) faults at 0x15d00fc51.
    Diff vs Wine: the path splits at 0x156f22e2c, a `cmove` fed by an index computed from the thread's StackBase
    (Beer 0x22670000 gives 8, Wine 0x23350000 gives 1) and a value read through ThreadLocalStoragePointer.
  - Windows randomizes stacks, so the index is not the bug; what it selects (TLS array contents and their heap
    placement) is the next thing to compare. Beer's TEB and TLS arrays are host mmaps (0x7ffff...); Wine's TLS
    array is in the process heap (0x26c33fb0).

### RE9: guest system calls during direct guest calls; exe thread-attach TLS on by default (2026-11-04, late night)

- **Root cause of the thread-attach failures.** Beer's Syscall User Dispatch selector is set to "block" only by the
  dispatch trampoline's return to the guest.
  - Guest code that Beer calls directly (TLS callbacks, DllMain, thread entries) ran with guest SYSCALL
    instructions going straight to Linux until its first import call returned.
  - RE9's thread-attach callback starts with `ZwAllocateVirtualMemory` through the full Windows stub. Linux ran
    syscall 0x18 (`sched_yield`), which returned 0 and wrote nothing, and the protection then used the unset base.
  - `beer_call_init_routine` and `beer_call_thread_entry` now set the selector to block around the guest call.
    A host system call made while blocked is trapped and re-executed, so this is safe.
  - DllMain and DLL TLS callbacks on thread attach/detach also go through `beer_call_init_routine`.
- **The `StackBase mod 9 == 1` check** inside that callback is an opaque predicate. Both branches work once the
  system calls are served (tested with a temporary experiment, since removed).
- **Executable thread-attach TLS callbacks are on by default** (`BEER_EXE_THREAD_TLS=0` turns them off). They were
  opt-in because RDR2's Arxan thread callback hung, most likely because of the same system-call bug. RDR2 is not
  installed here, so that is untested.
  - Sekiro, RE8 and Chained Together render, and the unit tests pass.
- **RE9 now** gets past the protection's thread checks, through DirectInput device creation. It then crashes in the
  engine (`0x156792b02`, read of 0x8): a job thread looks a key up in a hash map whose bucket array was never
  allocated.
  - The map is filled by F2 (`0x1453c9b10`), which F1 (`0x1453c6530`) calls with a count read from a message
    object (`[r12+0x34]`).
  - Under Wine the count is 10 (later 8): a list of engine objects (vtable `0x14af61c30`, no RTTI). Under Beer it
    is 0.
  - The cause was BD12's `D3D12_OPTIONS.TiledResourcesTier = 0` (see the next entry), not device enumeration.

### RE9: TiledResourcesTier 2 and GetResourceTiling (2026-11-05)

- **Cause of the empty map.**
  - F1 (`0x1453c6530`) passes F2 a list of five CPU-visible GPU buffers: four with vtable `0x14af61c30` (heap types
    3 and 2, readback and upload) and one with `0x14af61e40`.
  - Under Wine the message lists 10 entries. Under Beer it has count 0 and a null array.
  - Bisecting the BEER_FAKE_CAPS answers found the deciding field: `TiledResourcesTier`. At tier 0 or 1, RE9
    crashes. At tier 2 or higher, it creates about 11 small reserved buffers (4 B to 2 MiB, UAV) and continues.
  - The tier-0 path is effectively untested on Windows, because D3D12 hardware generally reports tier 2 or higher.
- **Fix** (`graphics/d3d12v/bd12_com.c`):
  - OPTIONS reports `TiledResourcesTier 2`.
  - Reserved resources stay fully resident.
  - `GetResourceTiling` now fills its outputs with the D3D12 standard 64 KiB tile shapes, packed mip tails per
    slice, and subresource tilings. It was an empty stub that left them uninitialized.
  - `UpdateTileMappings` and `CopyTileMappings` stay no-ops. They log once, because heap-tile aliasing and
    zero-reading NULL tiles are not reproduced.
  - RE9 does not call them during startup. A title that relies on mappings needs real Vulkan sparse binding
    (this Intel UHD 770 driver supports sparse buffers and 2D images).
- **Tests.** `bd12_com_test` covers the tier, a one-tile buffer, and a 2D array with a packed tail.
  - `make test-d3d12v` does not link: its source lists predate bd12_live, cbtweak and formats. The COM test was
    run by linking it with all BD12 sources and stubs for the DXIL translator and JSON helpers.
- **Checks.**
  - Sekiro (title screen, 57 fps), Chained Together (menu) and RE8 (loading) render.
  - test-input, test-steam and test-ki-dispatcher pass.
  - bd12_com.c compiles for ARM64.
- **Debugging note.** gdb hardware breakpoints do not fire on Beer's main guest thread. Use software breakpoints
  there, set after `beer_guest_enter`. BEER_HWBP needs perf_event_open, which is denied on this PC.
- **RE9 now.** No crash, about 1.7 GiB peak. It creates the swap chain and presenter but presents nothing.
  - The init job thread waits forever in `WaitForSingleObject([obj+0x3a90])`, called from `0x145555ebf`.
  - The main thread idles in GetMessageW. This is the next boundary.
  - `BEER_API_TRACE` still breaks C++ exception unwinding in RE9 (an XeSS throw goes unhandled).

### RE9: residency fence, XMM6 in DirectInput, audio formats, IoRing caps (2026-11-05)

RE9 now presents about 140 frames (black screen), then stops. Each fix below moved the stop point later.

- **`ID3D12Device3::EnqueueMakeResident` never signalled its fence** (`graphics/d3d12v/bd12_com.c`, slot 50).
  - It was `obj_ok`. RE9's F1 queues a GPU `Wait` on that fence (renderer `+0xf33248`, value `+0xf33250`).
  - All D3D12 queues share one Vulkan queue, and every submission waits on the previous one. So the unsignalled
    wait stalled all GPU work, and the presenter's `vkDeviceWaitIdle` (in `destroy_swapchain`) hung while
    holding `g_x11.lock`. The main thread then blocked in `GetMessageW`.
  - BD12 never evicts, so `EnqueueMakeResident` now signals the fence immediately. `bd12_com_test` covers it.
  - The structural risk stays: a D3D12 queue wait on a fence that a later submission from another queue signals
    would still deadlock the single serial Vulkan timeline.
- **DirectInput and DirectSound COM methods clobbered XMM6–15** (`loader.c`).
  - `loader.c` is built with `-mno-sse`, so its ms_abi methods cannot preserve the nonvolatile XMM registers
    across libc calls. RE9's game loop keeps `QueryPerformanceFrequency` in XMM6; after
    `IDirectInputDevice8::GetDeviceState` it held a host pointer.
  - The frame limiter (`0x140093310`) then divided by ~0, its accumulator became 0x8000000000000000, and the loop
    never ended after the third frame.
  - The `IDirectInput8`, `IDirectInputDevice8`, `IDirectSound8` and `IDirectSoundBuffer8` vtables now go through
    `beer_guest_com_vtable`, like DXGI. AddRef and Release stay direct.
  - The other `loader.c` vtables have the same exposure and are not routed yet: Steam (not COM; slots 1 and 2
    are not AddRef/Release), FMOD, D3D blob and D3D11.
- **The endpoint `IPropertyStore` answered every key with the device name** (`audio/wasapi_compat.c`).
  - RE9's audio (Wwise) read `PKEY_AudioEngine_DeviceFormat` as a blob and crashed reading `nChannels` at
    address 0x2.
  - Keys now return their Windows types:
    - names (`PKEY_Device_*`, `PKEY_DeviceInterface_FriendlyName`): VT_LPWSTR;
    - device and OEM format: a VT_BLOB holding a 48 kHz stereo float32 WAVEFORMATEXTENSIBLE;
    - FormFactor and PhysicalSpeakers: VT_UI4;
    - anything else: VT_EMPTY.
  - `PropVariantClear` now frees VT_BLOB data (`platform/win32_native_info.inc`).
- **`GetMixFormat` returned 16-bit PCM.** On Windows the shared-mode mix format is always float32 extensible.
  - Wwise copies the base fields and marks the format float. That produced 16-bit/align-4 "float", which
    `Initialize` rejected (AUDCLNT_E_UNSUPPORTED_FORMAT), and RE9 retried about 1300 times.
  - It now returns 48 kHz stereo float32 extensible; float clients are converted to PCM16 as before.
  - `Initialize` logs its result, and the bytes of a rejected format (first 4 only).
  - `test-audio` passes.
  - This changes what every WASAPI game sees, so regression-check the FMOD and WASAPI titles.
- **`QueryIoRingCapabilities`** resolved to the generic zero stub, which means S_OK with the capabilities left
  unwritten. It now reports `HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)` with cleared capabilities.
  - DirectStorage looks it up, but no call was seen before the stall. This is a correctness fix, not RE9's
    current blocker.
- **Current boundary: a per-frame job never completes.**
  - Every frame the game loop dispatcher (`0x14561b5c0`) sets the job manager `*0x14e815d98`:
    `+0x1b8` = 0 (done) and `+0x1bc` = 2 (expected), at `0x14561b72f`/`0x14561b739`.
  - It pushes tasks to the scheduler `*0x14e83a698`, a lock-free tagged queue at `+8..+0x20`, waking workers with
    SetEvent. It then spins in `0x1455e5000` (predicate `0x1456d8870`: done == expected and every item's
    `+0xdb8 == -1`).
  - At the stall: done=1, expected=2, all queues empty, all 11 workers waiting on their events
    (`0x60000280..28a`), and all 12 manager items idle. The game-loop thread completed its own terminal job
    (`0x14531d874` inside `0x14531d740`). The second terminal job is never finished.
  - Next step: log every write to `+0x1b8`/`+0x1bc` over many frames (watchpoints work on worker threads). Then
    compare which thread normally finishes the second terminal job with what happens in the last frame, and
    check DirectStorage. Its worker polls an SRW lock in a loop, and another thread sits in
    `WaitForMultipleObjectsEx(3, alertable, INFINITE)` (Wwise or DirectStorage).
- **Measurement notes.**
  - The `[FENCE] Present #` log prints only the first 5 presents and then every 300th, so "5" means "under 300".
    Count with a gdb breakpoint on `sc_present`.
  - The overlay's FPS freezes at its last value when presents stop.
  - 0x406d1388 (thread naming) exceptions are normal. The one C++ exception before the stall is handled.
- **Regression status for this batch: not verified.**
  - Sekiro, RE8 and Chained Together still rendered after the DirectInput/DirectSound routing, before the audio
    format change.
  - Chained Together's overlay read 7.2 fps against 15.2 earlier, and Sekiro ran gameplay at 7.6 fps. A
    possible slowdown from routing DirectInput through the trampoline was not A/B tested.
  - These checks are deferred until RE9 works, by the user's choice (separate branch).

### RE9: critical sections and SRW locks released by another thread, aliased VA entries, one audio client per Activate (2026-11-04)

RE9 used to stall after about 140 frames (the per-frame job never completed). It now presents steadily at ~110-125 fps
(RTX 2070 SUPER, 1920x1080) for 4+ minutes with no freeze or exception. All fixes are generic.

- **Critical sections can be left by a different thread** (`loader.c`, `impl_*CriticalSection`).
  - The stall was a critical section entered on one thread and left on another. The section had been a recursive
    pthread mutex, which refuses an unlock by a non-owner (EPERM) and stays locked forever. The guest's
    `CRITICAL_SECTION` fields said "free", so the next worker to enter blocked and its job never finished.
  - Seen: entered at RE9 RVA 0x27cb2a on one thread, left at RVA 0x5315538 on another.
  - Each section is now a binary semaphore (any thread may release it, as with Windows'
    `LeaveCriticalSection`), plus owner and recursion bookkeeping. A Leave of a free section is logged (`[CS]`) and
    ignored.
  - `SleepConditionVariableCS` uses the same Enter/Leave.
- **SRW locks likewise** (`srw_*_dbg`).
  - They were built on `pthread_rwlock`, where glibc decides "writer unlock" by comparing the caller with the
    recorded writer. A release from another thread was taken as a reader unlock and corrupted the lock.
  - The state (writer flag, reader count, waiting writers) is now explicit under a short-held mutex plus condition
    variable. Waiting writers come before new readers.
  - `TryAcquireSRWLock*` share the same logic.
- **Diagnostics.**
  - The SIGUSR1 stack dump now prints `blocked on CRITICAL_SECTION <addr>`, with the guest fields, the host owner tid
    and the guest RVA where the owner entered.
- **BD12 VA table kept freed buffers** (`bd12_device.c`, `va_remove`).
  - Placed resources that alias one heap offset share a device address. `va_remove` only checked the first entry
    with that VA, so destroying an alias that sorted later left its entry in the table.
  - A later root SRV/UAV resolved the address to freed memory. The fault was in `buffer_view_impl`, from
    `cl_dispatch` → `resolve_one`; the freed buffer still carried a glibc tcache header.
  - `va_remove` now searches all entries with the same VA.
- **WASAPI: every `IMMDevice::Activate(IAudioClient)` creates an independent client**
  (`audio/wasapi_compat.c`, `wasapi_owner_new`).
  - The same initialized client used to come back, so the second stream's `Initialize` failed with
    `AUDCLNT_E_ALREADY_INITIALIZED` and RE9 (Wwise) retried it ~1700 times.
  - Now both streams initialize first time. `test-audio`'s WASAPI test passes.
- **Still open.**
  - The one Beer audio stream is silent (RMS 0) at the start screen, including after Enter presses.
  - RSS grows by ~3 MB/s while running (3.2 → 4.0 GiB in 4 minutes); the source isn't found yet.
  - What is on screen is unverified here. Beer's screenshot hook only runs in the presenter's post pass, and RE9's
    R10G10B10A2 back buffer takes the direct-blit path (`vulkan_presenter.c`, `direct_blit`), which skips it.
  - Not regression-tested on other titles. The critical-section and SRW changes affect every game.

### RE9: cross-queue waits held on the CPU (2026-11-05, Intel UHD 770)

- **What stopped RE9 here after the critical-section fix: a GPU deadlock.**
  - Queue A `Wait(F, 1)` came before queue B's `Signal(F, 1)`, both submitted by the game in that order.
  - Every BD12 submission goes to one Vulkan queue and waits on the previous one (the retire timeline). So B's
    signal was chained behind A's unsatisfiable wait, and the GPU never got past it.
  - The presenter then blocked in the Intel driver (`drmSyncobjTimelineWait` under
    `vulkan_presenter_present_image`, through MangoHud), and frames stopped a few presents in.
- **Fix** (`graphics/d3d12v/bd12_com.c`, `queue_push`):
  - D3D12 queue operations (ExecuteCommandLists, Signal, Wait, Present, and the downlevel Present) now go through
    a per-queue CPU hold.
  - A `Wait` whose value is not yet claimed (`BD12Fence.signaled`, claimed in `com_submit` under `submit_lock`, or
    by a CPU Signal) holds that queue's work, including later presents, in order.
  - Every queue Signal and CPU `ID3D12Fence::Signal` flushes the held work as far as it can.
  - Unheld work is submitted outside `defer_lock`.
  - Recorded lists stay valid while held: `Reset` creates a new `BD12CmdList`, and the allocator owns the old one.
  - `bd12_com_test` covers it: A waits on F(1) then signals G(1); B signals F(1) afterwards, and G must complete.
  - In RE9 the hold engages hundreds of times and releases each time (`[FENCE] queue … holds its work`).
- **What RE9 does now.**
  - Under gdb (no breakpoints), it passed Present #300 by 80 s, fence values around 400, with the job manager
    healthy (25/25).
  - The render thread spends long stretches compiling pipelines synchronously: `cl_set_pso` → `pso_wait` →
    `pso_compile` → dxil-spirv on a 70 KB shader. The screen is still black at 100–190 s.
  - Anonymous memory is about 4.0 GiB at 30 s and grows slowly. Under this PC's 6 GiB unit cap (plus 1 GiB swap),
    systemd-oomd kills the run at about 100–170 s. Plain Wine also hits the cap after about 2 minutes.
  - Before this fix the run stalled at frame 5 and stayed at 3.0 GiB.
- **Next.**
  - Run with more memory, if allowed, to see whether loading finishes and the title appears.
  - Compile PSOs off the render thread (async at CreatePipelineState) so binding doesn't stall frames.
  - Find the memory growth.
- **Memory on this PC (Intel UHD 770, so GPU memory is system RAM):** RE9 needs more than the 6 GiB cap just to
  start, under Beer and under plain Wine alike.
  - At 60 s under the same cap (MemoryMax 6G, MemoryHigh 5500M, 1G swap):

    | | anon | swap | GPU (shmem) | total |
    |---|---|---|---|---|
    | Wine | 3.2 GiB | 0.95 GiB | 2.2 GiB | ~6.4 GiB |
    | Beer | 3.2 GiB | 1.0 GiB | 2.6 GiB | ~6.8 GiB |

  - systemd-oomd kills both once the unit sits at MemoryHigh. The user cannot raise the cap: more than 6 GiB
    exhausts the PC.
  - Not budget-driven: `BEER_SPOOF_GPU_VRAM_MB=2048` gave the same 6.8 GiB. Not settings-driven either: Low
    texture, mesh, shadow, effect, fog and visual quality gave the same ~4.1 GiB anonymous at 30 s.
  - About 2.3 GiB of Beer's anonymous memory sits in high host VMAs (merged regions of about 1.05 and 0.73 GiB),
    and their owner isn't found yet. They are not guest VirtualAllocs: the VM log shows those all low. 1M-slot
    descriptor heaps are only 128 MiB each (`sizeof(BD12Descriptor)` = 128).
  - The gdb mmap profiles were unreliable (hits only before `main`), and gdb runs get OOM-killed before the
    timed dump fires.
  - Since Wine's total matches, the remaining work on this PC is out of reach under the cap. RE9 progress needs a
    machine with dedicated VRAM, such as the collaborator's RTX 2070, or a much smaller footprint.

### RE9 under a 9 GiB cap: runs, but draws nothing and loading stops (2026-11-06)

- **9 GiB cap** (MemoryMax 9G, MemoryHigh 8500M, 1G swap), agreed with the user.
  - RE9 runs 5 minutes with no OOM kill and no crash, past Present #7500 (about 21–25 fps on the UHD 770).
  - Anonymous memory is 4.8–4.9 GiB and grows slowly.
- **The screen stays black.** Plain Wine at about 110 s shows black with a grey "LOADING" in the lower right (frame
  time about 4 s). Beer never shows the text.
  - `BEER_PRESENTER_CPU_STAGING=1` gives the same, so it is not the direct-blit present path.
  - A frame capture (`BEER_BD12_TRACE=1500 BEER_BD12_CAPTURE_DIR=… BEER_BD12_CAPTURE_RT=1`, 58 render passes)
    is all zero: every color and depth target, apart from three clears to 9.
  - The capture tool works: the same capture on Sekiro has content.
  - No draws are dropped (no `[BD12 DROP]`), and there are no PSO or DXIL failures.
  - `BEER_D3D12_SHADER_MODEL=6.5` changes nothing, so it is not the SM 6.6 bindless mirror.
- **Loading stops early.** `/proc/<pid>/io` rchar is 329 MiB at 30 s and 331 MiB at 150 s. Wine is at 1.2 GiB by
  60 s.
  - DirectStorage's own reads are fine: 952 overlapped ReadFiles on handles 0x70000007/8, and all 952 IOCP
    packets were dequeued.
  - Its I/O thread then polls `GetQueuedCompletionStatus` (dstoragecore rva 0x419e1) about 74% of a core, about
    590k calls.
  - It created no D3D12 queue of its own. The failed `ID3D12Device::QueryInterface` calls come from Streamline
    (`sl.interposer.dll`, `sl.common.dll`) and the exe, not DirectStorage.
  - Only the game polls fences (`GetCompletedValue`), and they advance.
- **Fixed on the way** (generic, kept):
  - `SetThreadpoolWait` on a pending wait now replaces it, as on Windows (generation counter in
    `tp_wait_thread`). Before, the first handle was kept. RE9's stall is unchanged by this.
  - The `ID3D12Device::QueryInterface` failure log prints the full IID and the caller.
- **Noted, not fixed:** every RE9 shader declares its CBVs as 256-element arrays at b0..b3, while root tables hold
  7–14 CBVs.
  - `resolve_one` walks the unmatched tail element by element: about 67M null lookups in 80 s. That costs
    performance but is not the black screen.
- **Next.**
  - Find why draws write nothing. Compare one simple draw (vertex count, viewport, bound VB/IB/CBV contents,
    depth state) against what the shader expects; the "LOADING" UI text draw is the target.
  - Find what the game waits on before issuing more loads (per-frame job graph, DirectStorage status arrays or
    events).

### PRAGMATA: past the GPU check, ~600 frames, then garbage job targets (2026-11-06, Intel UHD 770)

- **The "Unsupported graphics card" check now passes** with no spoofing. BD12 reports SM 6.6 (DXIL available) and
  OPTIONS11 int64 atomics on this Intel GPU.
  - Under the 9 GiB cap it creates the device and swap chain and presents ~600 frames (black on this machine).
  - The cross-queue hold engages and releases normally.
- **Fixed: `is_guest_stack_rsp` rejected the top 0x200 bytes of a stack.**
  - Threads start at StackBase−0x80 and the main thread at StackBase−0x88, so a fault in a thread's outermost
    frames (RSP = StackBase−0x158) printed `[FATAL] Invalid RSP ... outside guest stack` with an RSP inside the
    printed range, and killed the game instead of dispatching the exception.
  - The upper margin is gone; the guard margin at the bottom stays.
- **Current boundary:** a few seconds in, after `MFCreateSourceReaderFromByteStream` (intro movie setup), a worker
  thread's job runner calls a garbage function pointer.
  - In `0x144feae37` the game pops a node from its lock-free tagged job queue and calls `call *[node+8]`.
  - The result is illegal-instruction (0xc000001d) or execute faults at a different exe address every run
    (0x144b58510 `ud2`, 0x142c18b9d, 0x141a569dd, 0x140eb924f). The game then starts CrashReport.exe.
  - In 3 of 4 runs the fault is in a freshly started thread (RSP = StackBase−0x158); with MF diagnostics on it moved
    elsewhere (RSP 0x7abde638). So it is timing-sensitive, consistent with job data being corrupted or published
    early, not one bad call.
  - Suspects: Beer's Media Foundation objects writing beyond a game buffer; a COM method that clobbers callee-saved
    XMM registers (like the DirectInput case — check `loader.c` / `media_foundation.c` vtables not routed through
    the trampoline); the one `CoCreateInstance` that fails (clsid 271c3902-6095-4c45-a22f-20091816ee9e,
    iid bb420aa4-765b-4a1f-91fe-d6a8a143924c, E_FAIL).
- **Noted:** `on_crash_impl` still carries executable-specific RVA recoveries (`0x2392201`, `0x23ab7d0`,
  `0x23ab81f`, `0x23ab82b`) from an older bring-up, which breaks the no-exe-specific-patches rule. Revisit.

### RE9 renders: asynchronous Media Foundation source reader; SSE build for guest-called COM objects (2026-11-06, RTX 4070 Ti SUPER)

RE9 now goes past the black RE Engine logo. It shows the first-run camera settings menu with a live 3D preview
(~148 fps), then the black-and-white opening scene. Peak ~5.7 GiB under the 9 GiB cap.

- **Cause of the black screen and the loading stall: the logo video's asynchronous source reader** (`media/media_foundation.c`).
  - RE9 sets `MF_SOURCE_READER_ASYNC_CALLBACK` (`{1E3DBEAC-BB43-4C35-B507-CD644464C965}`, mfreadwrite.h). Beer only
    recognised `{9159BB7C-…}`, so the reader stayed synchronous, and the output-less ReadSample result was dropped.
    The standard key is now tried first; the old one stays as a fallback.
  - Asynchronous ReadSample released the decoded frame, then called OnReadSample with a NULL sample, and read the
    freed sample's timestamp. The sample is now passed to OnReadSample and released after the call. The
    synchronous-with-callback path no longer leaks a reference per frame. Video and audio are fixed alike.
  - OnReadSample ran inside the caller's ReadSample. RE9 holds a lock that its callback also takes, so it
    deadlocked on the first frame.
    - Asynchronous ReadSample and Flush are now queued to one worker thread per reader.
    - The thread comes from the loader's `beer_mf_start_guest_worker`: TEB set, DLL thread attach/detach, as for
      threadpool threads. It completes each request through OnReadSample/OnFlush, as Media Foundation's work
      queue does.
    - A Flush drops queued reads. Releasing the reader while its worker runs hands the free to the worker.
  - `[MF QI]` (with BEER_MF_DIAGNOSTICS) logs interface queries. `mf_shell_query_interface` still answers every
    IID with the same object; that needs real per-interface answers.
- **Guest-called COM objects built with SSE** (`Makefile`).
  - `audio/wasapi_compat.o`, `media/media_foundation.o` and `platform/win32_tsf.o` were built with the loader's
    `-mno-sse`, so their directly-called ms_abi methods could not preserve XMM6–XMM15 across libc calls. That is
    the DirectInput bug class.
  - They now use `D3D12_ABI_CFLAGS`, where GCC saves and restores XMM6–XMM15. This is a likely suspect for
    PRAGMATA's corrupted job pointers too; retest it.
  - `make test-audio` passes. `make test-media` already failed to link (missing presenter symbols, unrelated).
- **Checks.** RE8 still runs (user-checked; the crash in my log was its shutdown after the window was closed).

### Onimusha: Way of the Sword reaches its first in-game screen (2026-11-06, RTX 4070 Ti SUPER)

Onimusha (`/mnt/56A4064AA4062CD5/Games/Onimusha - Way of the Sword/OnimushaWotS.exe`, a cracked copy with
`vcruntime140.dll` → `vcruntime140.v38` and `steam_api64.v38`/`voices38.v38`) now shows the
"No saved data exists. Creating new saved data." dialog at 60 fps, ~2.8 GiB.
**It needs `BEER_STEAM_API_MODE=guest`** (see the last bullet).

- **Oracle.** Plain Wine uses its builtin vcruntime140 and skips the crack's hook of the exe entry point.
  `WINEDLLOVERRIDES='vcruntime140=n,b' wine ./OnimushaWotS.exe` follows the Windows path and launches the game.
- **Executable TLS process-attach callbacks** run through `beer_call_init_routine` (`executable_tls_process_attach`):
  guest system calls are blocked and the Windows register state is set, as for DLL init routines.
  The protector's callbacks make direct `syscall`s.
- **PE export forwarders** (`guest_dll_resolve_forwarder`, `guest_dll_export_depth`).
  - `module.Function` and `module.#ordinal` are followed for guest DLLs. Example: the proxy `vcruntime140.dll`
    forwards to `vcruntime140.v38.memcmp`.
  - The module name is split at the last dot; `.dll` is added only when the name has no extension.
  - There is a depth limit and a self-forward check.
- **Entry registers** (`platform/win32_entry.c`): RDX = entry and R8 = PEB on entry, as BaseThreadInitThunk leaves
  them. `win32_entry_test` checks this.
- **Direct syscalls return RCX = the address after `syscall` and R11 = RFLAGS**
  (`platform/win32_syscall.c`, tested).
  - Under syscall user dispatch the instruction never runs, so the guest used to see its old RCX/R11.
  - This is hardware-correct, but it was not Onimusha's blocker.
- **Images and section views at kernel-chosen addresses are 64 KiB aligned** (`beer_mmap_granular` in
  `platform/win32_nt_section.c`, tested).
  - It covers the exe and DLL relocation fallbacks, plus NtMapViewOfSection image and file views.
  - Example: `ucrtbase.dll` used to land at `0x7ffff5a02000`. Code that finds a module header by rounding down to
    64 KiB missed it.
- **Relocated DLLs get the actual base in the in-memory `OptionalHeader.ImageBase`**, as the exe already did and as
  the Windows loader does.
- **The blocker: an integrity check over `steam_api64.dll`.**
  - The SIGILL at `0x1534cc411` (mid-instruction) came from a static initializer, `_initterm` entry `0x140f39370`.
  - The initializer walks `PEB->Ldr`, finds `steam_api64.dll`, and hashes its code section (RVA 0x11000, 0x2f000
    bytes). It then jumps to a target derived from the hash.
  - In `compat` mode that module is Beer's synthetic facade at `0xFEE50000`, so the hash is wrong. With
    `BEER_STEAM_API_MODE=guest` the game's own `steam_api64.dll` loads, as on Windows, and the check passes.
  - Not decided: whether Beer should choose guest mode automatically, for example when the game ships its own
    non-Valve `steam_api64.dll`, or leave it as a per-game setting.
- **Debugging notes.**
  - Single-step traces (gdb) go down a different path inside the protector. Treat them as untrustworthy past its
    checks; `pushf` sees the trap flag.
  - `BEER_API_TRACE` stops after 6000 calls by default. Use `BEER_API_TRACE_FROM=N BEER_API_TRACE_COUNT=M` to see
    later calls.
  - `pkill -f "[O]nimushaWotS"` matches the launching shell's own command line and kills it.
    Use `pkill -x` / `pkill <name>`.
- **RE9 check.** It still runs at ~160 fps. It now stops at an "Add-ons from another region cannot be used" dialog.
  The dialog stays with all three of today's loader changes disabled, so it is game state (probably saves from the
  19:33 session), not a regression.

### Onimusha: past "Checking for additional game content" to the main menu (2026-11-07)
- **Result:** with the automatic Steam mode (guest, because the game ships `steam_api64.dll`) the game passes the add-on check and reaches the main menu (New Game, Settings, Mini Digital Soundtrack, Online Store, ...) at 60 fps, ~4 GB RAM.
- **Cause:** the cracked copy's Steam emulator (`steam_api64.v38`, a GSE build) resolves its install folder with `GetFullPathNameW("Z:.")`. On Windows a drive-relative path means that drive's current directory; Beer returned `Z:`. The emulator then reported `Z:\` as the install folder and the game opened `Z:\\dlc\re_dlc_stm_*.pak`, which does not exist, so the check never finished. Wine's oracle trace (`WINEDEBUG=+file`) showed the same calls with `Z:\<game folder>\\dlc\...`.
- **Fix:** `platform/win32_full_path.c` (`beer_win32_full_path`, tests in `win32_full_path_test.c`, part of `make test-input`) replaces the loader's ad hoc normalizer for GetFullPathNameA/W: drive-relative `X:rel` (current directory when on that drive, the root otherwise), rooted `\x` on the current drive, trailing separators kept, UNC roots, `\\?\` and `\\.\` paths unchanged.
- **WinHTTP (not the blocker, but now Windows-like):**
  - `platform/win32_winhttp_url.c`: `WinHttpCrackUrl` (was a stub returning failure).
  - `platform/win32_winhttp.c`: session/connect/request handles, options, status callbacks, HANDLE_CLOSING last, sends fail as offline (`ERROR_WINHTTP_NAME_NOT_RESOLVED`; async through REQUEST_ERROR on a guest-capable worker). Successful calls leave `GetLastError() == 0`. Every call logs `[WINHTTP] ... from <guest address>`.
  - The crack's `voices38.v38` replaces the game's `WinHttpConnect` import with `xor rax,rax; ret`; the game reads GetLastError afterwards. Wine shows the same two Open/SetTimeouts/Close attempts against `https://hjm.rebe.capcom.com`.
- **Steam API mode default:** when `BEER_STEAM_API_MODE` is unset or empty and the exe's folder has `steam_api64.dll`, the loader uses `guest`; otherwise `compat`. An explicit value always wins (log: `[STEAM] static Steam API mode (automatic): ...`). The manager's "Automatic" still means `official` for Steam installs and leaves the variable unset otherwise.
- **Debugging notes:**
  - `pgrep -x loader` never matches (the loader renames its process); use `pgrep -f "^./loader --audio"`.
  - gdb cannot attach (ptrace_scope); `BEER_THREAD_DUMP_AT=<s>` now covers exe addresses up to 0x180000000 and guest DLLs.
  - The API trace filter used `strtok` from many threads and crashed the loader; it now uses `strtok_r`.
- **Open:** the main-menu background is nearly black; not yet compared with Wine at the same screen.

### Onimusha: shader compilation screen and pipeline libraries (2026-11-07)
- **Finding:** Beer answered `CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE)` with no support at all, and `ID3D12Device1::CreatePipelineLibrary` was E_NOTIMPL. Onimusha therefore skipped its "Game File Optimization: shaders are currently being compiled" screen (Wine with vkd3d-proton shows it). With library support reported, the screen appears with the full title scene behind it.
- **Added:**
  - `graphics/d3d12v/bd12_pipelib.c`: ID3D12PipelineLibrary/1. It stores names and kinds; Load*Pipeline rebuilds from the caller's description, so compiled code comes from BD12's on-disk VkPipelineCache. Blobs carry vendor, device, driver version and pipelineCacheUUID; another GPU gives ADAPTER_NOT_FOUND, and another driver or a foreign blob (vkd3d-proton's `shader.cache2`) gives DRIVER_VERSION_MISMATCH. Tests in `bd12_pipelib_test.c`, part of `make test-input`.
  - `bd12_pso.c`: identical shader bytecode is shared (reference-counted) between pipeline descriptions instead of copied per pipeline. This saved ~1 GB in Onimusha's compile phase.
- **Open (why library support is behind `BEER_D3D12_PIPELINE_LIBRARY=1`):** with it on, Onimusha stores ~38,000 pipelines in ~20 s, its own 640 MB block arena fills (allocator at 0x144b22980 returns NULL), and a copy into the NULL block crashes in `vcruntime140.v38`. Not explained yet. Theory: Beer creates pipelines instantly (compilation is deferred), so the game's compile threads are never paced the way real compilation paces them. `BEER_BD12_ASYNC_PSO=1` did not change it.
- **Checked and ruled out:** the SRW lock implementation (shared/exclusive logic is sound) and TLS-block sharing. Host threads inherit the creating thread's GS and so appear to share a TEB, but they are driver threads that do not run game code.
- `CreatePipelineLibrary` itself always works; only the feature report is gated.

### Onimusha title: video background without menu (2026-11-07)
- **Symptom:** the title video played with no menu; for single frames the menu showed over black.
- **Cause:** the reader's video output type had no `MF_MT_FRAME_SIZE`/`MF_MT_FRAME_RATE`. Beer stored them under `1685aee2-…`/`c447c6c5-…`, which are not SDK GUIDs (RE Engine sets them privately on its requested type). `SetCurrentMediaType` also replaced the output type with the caller's partial type. The game locked every frame and never read it, so its own picture had no video. Beer's direct NV12 blit (`beer_mf_composite_pending_frame`) then replaced whole frames with raw video, hiding the menu.
- **Fix (media/media_foundation.c):**
  - Real GUIDs (checked against the Windows SDK `mfapi.h`), plus default stride, pixel aspect, interlace, independent/fixed-size samples and sample size on the NV12 type.
  - Video `SetCurrentMediaType` keeps the complete native type, as audio already did.
  - The direct blit is now off by default (`BEER_MF_COMPOSITE=1` restores it).
  - Buffer and sample `QueryInterface` refuse unknown IIDs (logged once).
  - `BEER_MF_DIAGNOSTICS` logs attribute reads that miss.
- **Result:** the title shows the video with the menu (user-confirmed).
- **Not yet checked:** RE9 and PRAGMATA videos, and RE8, which the blit was written for.
- **Other:** `[BD12] texture with DXGI format N is not supported` is now logged once per format. `BEER_BD12_FORMAT_LOG` and `BEER_BD12_UPLOAD_LOG` are diagnostics. `make test-media` already failed to link, and its test segfaults at HEAD too.

### Borderless window stayed 1920x1080 (2026-11-07)
- Onimusha creates its window at a default 1920x1080, switches it to WS_POPUP, and sizes it with `IDXGISwapChain::ResizeTarget(2560x1440)`. BD12's ResizeTarget was a no-op.
- Fix: ResizeTarget now resizes the window's client area (AdjustWindowRectEx with the current style, then SetWindowPos with NOMOVE). The loader provides this through `bd12_com_set_window_client_resizer`. The existing xwayland rule then turns a borderless window that covers the desktop into compositor fullscreen (`[XWAYLAND] borderless 2560x1440 covers desktop -> fullscreen=1`).
- Ray tracing / path tracing options stay greyed out: BD12 reports raytracing tier 0 unless `BEER_DXR=1`. DXR is experimental (RE8: scene dark, reflections OK). Path tracing additionally needs features BD12 does not have.

### Mouse clicks passed through the game window (2026-11-07, GNOME 50 / mutter, XWayland)
- **Symptom:** keyboard input reached the game, but the pointer (cursor shapes, clicks) went to the Wayland window underneath. This predates the borderless work and affects every Beer window under mutter.
- **Cause:** the loader created the X11 window already mapped (`xwayland_window_create(..., 1)`) and applied `_MOTIF_WM_HINTS`/size hints afterwards. Mutter framed it through `mutter-x11-frames` (a stale 51x88 frame with `_MUTTER_FRAME_FOR` = the game window) while the window stayed parented to the root. The compositor then gave the window almost no input region.
- **Fix:** create the window hidden, apply icon, style and size hints, then map it on `WS_VISIBLE` or `ShowWindow` (as Win32 does). The native focus request moved from create to the first map (`xwayland_window_show`). User-confirmed.
- **Tools used:** a stand-alone harness that links `platform/xwayland_backend.c` with stubbed Vulkan presenter symbols reproduces Beer's X calls without a game. Mutter frames are visible in `xwininfo -root -tree` as `"mutter-x11-frames"`.

### RE9 ray tracing / path tracing options (2026-11-07)
- **Gate found:** RE9 offers Ray Tracing only on a "DX12 Ultimate" device: DXR 1.1 (OPTIONS5, `BEER_DXR=1`) **and**
  variable-rate shading (OPTIONS6, feature 30) **and** OPTIONS7 (feature 32: mesh shader tier / sampler feedback).
  Confirmed with diagnostic fake answers (`BEER_DXR=1 BEER_FAKE_FEATURES=30,32`); each one alone does not show it.
  BD12 implements neither VRS, mesh shaders nor sampler feedback, so nothing of this is advertised by default.
  Which OPTIONS7 field matters (mesh shaders or sampler feedback) is not yet split.
- **With the fake caps** the RT option appears and enabling it renders broken (BD12 DXR is incomplete: no local root
  signatures, collections, etc.). Path Tracing stays hidden.
- **0 GB VRAM** in the settings menu is unresolved and probably also hides Path Tracing. Ruled out as its source:
  DXGI GetDesc*/QueryVideoMemoryInfo (16 GB / 14.7 GB budget reported and read), D3DKMT QueryStatistics/registry,
  WMI (only `Win32_PnPEntity` is enumerated, no properties read), NVAPI LUIDs.
- **Under Wine** (vkd3d-proton reports DX Ultimate) the game also needs its `/WineDetectionEnabled:False` argument;
  Beer is not detected as Wine (the argument changes nothing under Beer).
- **Fixed along the way (real behaviour, kept):**
  - `ID3D12Device::GetAdapterLuid` returned 0; now the LUID DXGI reports.
  - NVAPI: DRS session/profile/setting calls (no profile, no setting found). Non-CUDA entries were hidden until a
    CUDA-capable device existed (the CUDA gate covered every entry after the CUDA block); now only CUDA entries are.
    Reflex is deliberately not exposed (no low-latency mode behind it).
  - WMI `Win32_VideoController` reports the real name/vendor/AdapterRAM/DriverVersion/PNPDeviceID; `Win32_PnPEntity`
    lists the GPU.
  - D3DKMT: `D3DKMTEnumAdapters2`, `D3DKMTOpenAdapterFromDeviceName`, `D3DKMTQueryStatistics`; KMTQAITYPE_QUERYREGISTRY
    reports absent values as absent (NGX asks for `NGXCore\NGXPath` there) instead of an empty success.
  - DXIL: raw/structured buffers fall back to storage buffers when texel buffers cannot express the shader (64-bit raw
    load/store), with exact offsets (`ssbo_alignment` 1).
  - DXR pipelines: no fixed shader/group/entry limits.
- **Diagnostics added:** `BEER_FEATURE_LOG=1` (every CheckFeatureSupport with input/output words),
  `BEER_FAKE_FEATURES=<list>` (the `BEER_FAKE_CAPS` answer for those features only), `BEER_NVAPI_LOG`, unimplemented
  IDXGIAdapter slots and WMI calls are logged.
- **NVAPI IDs RE9 queries that are undocumented** (dxvk-nvapi does not know them either): 0xAD298D3F, 0x593E8644,
  0x33C7358C, 0xA782EA46. `0x0DDAC234` = NvAPI_D3D12_GetCudaIndependentDescriptorObject (NGX/DLSS, not implemented).

### RE9 frame rate work (2026-11-07)
Same gameplay scene, RTX 4070 Ti SUPER: ~12–20 fps -> ~35–37 fps. Render thread is the limit (busy ~75%, main thread
waits on it, GPU 30–40%); nearly all of it is BD12 descriptor resolve (~3300 per frame).
- Critical sections: lock-free backend lookup (65536 buckets, recycled never freed). SRW/CS: cached host tid for the
  diagnostics fields (was a gettid syscall per acquire); SRW release wakes only when someone waits.
- Resolve: constant-buffer arrays use the single-pass array path (RE9 declares b0..b3 as 256-element arrays); binding
  candidate lists hold 32 parameters; empty slots share one null entry; per-element diagnostics checked once per set.
- Partially bound arrays: set-0 layouts mark arrays PARTIALLY_BOUND and draws write elements only up to the last one
  the root signature supplies (D3D12 leaves the rest undefined too). `BEER_BD12_NO_PARTIAL_ARRAYS=1` turns it off.
  Changing the layouts invalidates the driver's pipeline cache once (first run recompiles).
- Resolve cache now keyed on the root parameters the bindings can read; in RE9 it hits <1% (per-draw root arguments
  really change). The PROF line prints `resolve-cache hit/miss`.
- Tried and removed: large CBV arrays through the bindless heap mirror broke loading (DirectStorage never finished).
- Deferred (on-the-fly compiling works well enough; RE8 runs smoothly with it): shader translation is serialized by one global lock, its cache is a linked
  list, and translations are not kept between runs; pipelines compile on first bind on the render thread. Plan when
  revisited, behind a switch: on-disk SPIR-V cache keyed by shader bytes + loader/translator build + options; per-entry
  locking with a hash table; optional compile at CreatePipelineState on worker threads (watch driver memory, RE8).
- The game-side startup shader compile (ID3D12PipelineLibrary + SHADER_CACHE support, Onimusha's "Game File
  Optimization" screen) stays opt-in (`BEER_D3D12_PIPELINE_LIBRARY=1`); off, games compile on the fly.

### Onimusha: the game's own shader compile runs (2026-11-07)
- **Crash cause (Beer bug, all games):** `VirtualAlloc` kept at most 16384 live allocations in a fixed table
  (scanned linearly). Onimusha's own 640 MB arena fills during its pipeline precompile and it falls back to one
  `VirtualAlloc(MEM_COMMIT|MEM_RESERVE)` per pipeline (code at 0x144b22930); past 16384 Beer returned NULL and the
  game copied into it. The table is now a growable array sorted by base with binary search
  (`platform/win32_virtual_memory.c`); `win32_virtual_memory_test.c` covers 40000 live allocations (also ASan/UBSan).
- **Real compile:** Beer's CreatePipelineState used to return before building (first-use compilation), so the
  "compiling shaders" step only recorded ~43000 names in a second. With `BEER_D3D12_PIPELINE_LIBRARY=1` pipelines
  are now built at creation (`BEER_BD12_COMPILE_AT_CREATE=0` opts out; `=1` forces it without libraries), ~120 per
  second; library Load*Pipeline stays lazy (stored pipelines are already in the Vulkan pipeline cache). User:
  gameplay "significantly smoother" afterwards.
- Spec behaviour: StorePipeline now holds a reference until the library is released (`BEER_BD12_PIPELIB_NO_HOLD=1`
  for the old way). `CachedPSO` is parsed; `GetCachedBlob` is still E_NOTIMPL.
- **Open:** memory. One library held all 43314 compiled pipelines (peak ~8.9 GB RSS); the run was OOM-killed under
  the 9 GB cap ~2.5 min after compiling, before the game wrote `shader.cache2` (so the next launch compiles again).
  Candidate fix: when a library holds the last reference, drop the compiled VkPipeline (its code stays in the
  pipeline cache) and rebuild on use. The instant-run library file was moved aside as
  `shader.cache2.beer-instant-0635`; it had replaced Wine's `shader.cache2`.
- Also seen: a crash at game exit while Streamline unloads (after `WaitForSingleObject(NULL)` spam), not investigated.
- `BEER_SHADER_DISK_CACHE=1`: optional on-disk cache of translated SPIR-V (`~/.cache/beer/shaders`,
  `BEER_SHADER_CACHE_DIR`), keyed by shader bytes + loader/translator builds + SPIR-V options. RE9 second launch:
  6 fresh translations instead of 693; little effect on title-screen time (driver pipeline build dominates).
- Diagnostics: `BEER_BD12_PIPELIB_LOG=1` (library/create call counts).

## RE8 "stutters, then stops rendering after exploring" (2026-11-09)

Three separate faults looked like the same symptom. All three are fixed (uncommitted). The user's run after the fixes had no issues.

1. **Buffer-view pins never released** (`bd12_descriptors.c`, `bd12_mirror.c`). Heap-mirror slots pinned a texel-buffer view for every (buffer, format, offset, range) ever written, until the buffer died. RE8 rewrites descriptors at new offsets constantly, so pinned views grew without bound. `view_gc` could not free them but kept rescanning and rehashing under the device-wide `view_lock`. Every resolve thread then queued on that lock (resolve went from ~2.8 us to ~0.5 ms per call, 1–2 presents per 2 s), and the driver eventually refused new views, so descriptors resolved to null.
   - Fix: `pins` is now a count. Each mirror slot records the view it pinned (`MirrorPin`, calloc'd lazily per mirror). A rewritten slot unpins its old view after pinning the new one, and an unpinned view ages out after `VIEW_AGE_FRAMES`. A slot left unwritten keeps its pin, because the set still references that view.
   - `bd12_buffer_destroy` now frees views under `view_lock` (`bd12_buffer_views_release`). `bd12_buffer_view_unpin` takes the device explicitly and checks liveness and serial before touching the buffer; the first version read `buffer->device` from a freed buffer and deadlocked.
   - The profiler line now ends with `buffer-views=N pinned=M`.
   - Watch: in the clean run the counts still rose slowly (63k views / 18.6k pinned after ~15 min). Recheck in a longer session.
2. **SRWLOCK lost wakeup** (`loader.c` `srw_acquire_shared`). A reader blocked only by a queued writer could set `SRW_SLEEPERS` after that writer had already acquired and released the lock, then sleep forever. The dump showed the lock state at 0x2 with no holder and no writers. Fix: after setting `SRW_SLEEPERS`, re-read the writer count (all seq_cst) and retry if it is zero. This is a generic fix and affects every game.
3. **Live-registry tombstones** (`bd12_live.c`). Removals left tombstones that were never cleared, so lookups slowed as resources churned. The table is now rebuilt once tombstones reach CAP/16; readers stay lock-free, and the replaced table is freed at the next rebuild.

Other findings:
- **Xid 109 GPU timeouts** happened only in runs where the manager's speed slider was at 4–5x. In-flight work at the hang was indexed indirect draws. `BEER_VK_CHECKPOINTS=1` now also lists every op in flight for the reported lists, plus the indirect argument and count buffer VAs (`bd12_ckpt_args`). Not yet root-caused.
- **CPU profiling without perf:** `kill -USR1` stacks plus `addr2line -f -e loader <off>`. `perf_event_paranoid=4` and `ptrace_scope=1` block perf and gdb attach.

### RE8 distillery wine/blood transparent with a checkerboard pattern: SM6 tessellation patch size (2026-11-10)
- **Symptom.** Castle Dimitrescu distillery: the wine/blood on the floor shows as a blocky checkerboard of liquid and
  bare floor, in world space (blocks shrink with distance), shifting as the camera moves. Not affected by
  `BEER_BD12_SYNC_ALL` / `NO_RESOLVE_CACHE` / `NO_SET_CACHE`.
- **Found with** `BEER_BD12_CAPTURE_RT=1` + `BEER_BD12_TRACE_FILE`: the pattern first appears in the G-buffer pass of PSO
  37c5bb74ae3208f4 (topo=10, i.e. a patch list). Its DXIL hull shader 4f478510690a6274 takes a 1-control-point patch
  (quad domain, one tile per point, tess factors from the VS output `SUBDIV`).
- **Cause.** `hull_input_control_points()` (bd12_pso.c) only parsed the DXBC `dcl_input_control_point_count` token. DXIL
  hull shaders have no SHEX chunk, so it returned 0 and the pipeline used `patchControlPoints = 3`: patches were
  assembled from 3 points each, so most tiles were dropped or built from the wrong points.
- **Fix.** Also read `PSVRuntimeInfo.HS.InputControlPointCount` from the DXIL `PSV0` chunk (first word after the info
  size). Generic for every SM6 game with tessellation whose patch size is not 3. Verified in game: wine renders correctly.
- **Diagnostics added (trace-only):** `[PSOSHADERS]` lists hs/ds/gs hashes; `[DRAW]`/`[TRACE] execute_indirect` carry
  `list=` and `pso=`; `[TRACE] pass end list=.. rtNNN` maps capture files to the draws of that pass (the capture file
  hash is the last PSO of the pass). Note `BEER_BD12_GPU_PROF` only prints together with `BEER_BD12_PROF=1`.

### RE8 laggy spot: one tessellated SM5 draw is 70% of GPU time (2026-11-10, open)
- 47 fps, GPU 99% / 275 W, CPU idle, settings ImageQualityRate=1.3 (internal 3328x1871), RT off.
- `BEER_BD12_GPU_PROF=1 BEER_BD12_PROF=1`: PSO 44ea143159cce70c, one non-indexed draw per frame, ~14 ms. DXBC VS 01ca965b,
  HS c75fbbff (1-point quad patches, constant tess factors from an immediate constant buffer), DS 4b5b2c32, PS 25bc6424
  (3686 SPIR-V lines, two light-list loops, 2D-array + 1D-array samplers, blending, no depth): looks like a volumetric /
  light-shaft pass. Not affected by the PSV0 fix (DXBC). The user reports Proton is much faster at this spot, so this is a
  real BD12 gap (DXBC PS codegen, sampler/image setup, or tessellation path). Parked; user plays at ImageQualityRate=1.0.

## 2026-11-09: "Unsupported graphics card" again, and the RE9 CPU profile

- **"Unsupported graphics card" was the manager launching an old build.** `~/.beer/manager.json` had `"loader"` and
  `"steam_provider"` pointing at `/home/tejas/Projects/BeerLoader (Copy)/` (main @ dc4eb89, built 11-01), which has
  none of the CheckFeatureSupport fixes (OPTIONS11 AtomicInt64OnDescriptorHeapResource, TiledResourcesTier >= 2).
  They now point at this repo's `loader` and `beer-steam` (backup: `~/.beer/manager.json.bak-20261109`). Restart the
  manager to pick it up. If the message comes back, check which binary the manager runs before touching BD12.
- **The low fps on the first run after a pull is the cold shader cache, not steady-state cost.** The translation
  cache is keyed by `BEER_TRANSLATOR_SOURCE_KEY` (the translator sources), so a pull that changes the translator
  re-translates every RE9 shader (about 1,800) and misses the NVIDIA pipeline cache with them. About 7 cores sat in
  `libnvidia-gpucomp`/`nvvm` and the game ran at about 15 fps at 1440p for several minutes. The second run reached
  25 fps, and the third held a steady 59.9 fps with no new translations.
- **Guest-side fast paths for hot synchronisation imports (generic).** With warm caches, one RE9 job thread spent a
  full core in AcquireSRWLockExclusive/ReleaseSRWLockExclusive pairs. 25% of all samples were
  `beer_dispatch_trampoline` (host-stack switch, XMM6-15 save, 12-qword argument copy per call) for what Windows does
  with one interlocked instruction.
  - `emit_impl_thunk` now points the SRW Acquire/Release/TryAcquire imports (exclusive and shared) and
    GetCurrentThreadId at small assembly bodies in loader.c (`beer_fast_srw_*`, `beer_fast_get_current_thread_id`).
  - The import index stays in r10. The uncontended case is one `lock cmpxchg` on the guest's lock word using only
    rax/rdx, and GetCurrentThreadId reads the cached id from host TLS through %fs.
  - Anything that could block or must wake sleepers, a null lock, or an id not yet cached tail-jumps to
    `beer_dispatch_trampoline`, so the existing C implementation handles it unchanged.
  - Matching is by implementation pointer, so ntdll Rtl* aliases and GetProcAddress results get it too.
  - It is disabled under BEER_API_TRACE. BEER_FAST_SYNC=0 turns it off.
  - Result: trampoline share went from 25% to 2.3% of samples in the same scene. RE9 ran without crashes.
- **Native close requests are logged.** `[WIN] native close request -> WM_CLOSE`. Two test runs ended because
  something sent WM_DELETE_WINDOW, after which the game shuts down and shows its own "unhandled exception" dialog.
  This log line now marks it, so that sequence is not mistaken for a Beer crash.

## 2026-11-10: RE9 characters had flat grey skin (stencil-plane SRVs)

- **Symptom.** Every character's skin (faces, hands, bald heads) rendered flat clay-grey, with lighting but no albedo,
  while clothing was textured. RE Engine's skin/subsurface pass reads the depth buffer's stencil plane through an SRV
  to find skin pixels.
- **Cause.** `bd12_image_view_swizzled` defaults the view aspect to DEPTH for every SRV of a depth-stencil image.
  A stencil-plane SRV (`X24_TYPELESS_G8_UINT` 47, `X32_TYPELESS_G8X24_UINT` 22) therefore read depth bits, and
  `bd12_dxgi_reads_stencil()` existed but was never used. D3D also returns stencil in `.g`, while a Vulkan
  stencil-aspect view returns it in `.r`.
- **Fix (generic, `dev_create_srv_impl`).**
  - A stencil-plane view format selects the STENCIL aspect.
  - The view swizzle comes from `bd12_dxgi_srv_swizzle()`. It composes the SRV's **Shader4ComponentMapping**
    (desc + 8, previously ignored: per-component select of R/G/B/A, force 0, force 1) with where each D3D memory
    component lives in Beer's view. For stencil planes that is G to R, with R/B = 0 and A = 1; for A8_UNORM it is
    A to R.
  - A mapping without bit 12 is treated as the default 0x1688.
- **Also added.**
  - `CopyTiles` (command list slot 18, previously `cl_noop`). It copies 64 KiB tiles between a buffer and a reserved
    resource, with or without a box, wrapping across subresources; packed mip tails are skipped and logged.
  - `BEER_TILE_LOG=1` logs UpdateTileMappings requests. RE9 only tile-maps reserved buffers, from dedicated 16 MB
    heaps with no placed aliases, so full-resident emulation is correct for it.
- **Screenshots of direct-blit back buffers.** The `screenshot` control command and hotkey now work when the back
  buffer is BGRA8 or R10G10B10A2. That frame is blitted (format-converting) into the RGBA8 upload image and goes
  through the post pass. Driving RE9 with `drive.py key 13 28` (Enter) and `key 70 33` (F, Continue) plus `shot`
  reaches gameplay for checks like this one.
- **Lead for tomorrow (unverified):** BD12 picks UPLOAD heap memory that *avoids* DEVICE_LOCAL (bd12_device.c
  `pick_memory_type`, upload=type 2 on the 4070 Ti SUPER), so shaders that read UPLOAD buffers directly (light lists,
  per-pixel loops) go over PCIe. vkd3d-proton prefers device-local host-visible (ReBAR) memory for upload heaps. Check
  which heap PS 25bc6424's t1 (uint texel buffer) and CBVs live in, then try ReBAR for upload heaps. Work branch: BD12Perf.

### RE8 "older build was faster": SM6 pack + heap mirror; root push + descriptor buffers is now the default (2026-11-10, BD12Perf)
- **Symptom.** Same spot (castle, ImageQualityRate 1.0): `3240eb5` (2026-10-31) 135-140 fps, current default 67 fps with the
  GPU at 39%: CPU-bound in descriptor resolve (~1.35 s per 2 s window, ~3000 resolves/frame, resolve cache
  hit=123 vs miss(state)=357k: the game changes root constants/CBV VAs per draw, so per-draw sets can't be cached).
- **Cause.** Not a code regression: since `df53fe0` (real capability reporting) RE8 gets SM 6.x and loads its DXIL pack.
  The old build loaded no DXIL and created no heap mirror (it also *dropped* every tessellated draw: "1-control-point
  patch list without tessellation"). The DXIL path's default binding (1M-slot heap mirror + per-draw sets, mirror
  `write_slot` on every CopyDescriptors, `view_lock` per texel view) is the slow part.
- **Measured** at that spot: root push + descriptor buffers 148 fps, GPU 96% (resolve 2 ms per window). Long play
  session in that mode (RT off, SM 6.0 pack): no Xid, median 171 fps, min 86.
- **Change.** Root push with descriptor buffers is the default wherever `VK_EXT_descriptor_buffer` is available
  (vulkan_context.c requests it unless `BEER_BD12_ROOT_PUSH=0` / `BEER_NO_DESCRIPTOR_BUFFER=1`; `bd12_root_push_enabled`
  auto = `device->db != NULL`). Without descriptor buffers (ARM64 drivers, old GPUs) it stays per-draw; the heap-mirror
  root push variant (overexposure bug) is only used with an explicit `BEER_BD12_ROOT_PUSH=1`. Manager: the toggle is now
  the opt-out "Per-draw D3D12 binding (old path)" (`BEER_BD12_ROOT_PUSH=0`).
- **Open:** the RT-on SM 6.5 hang (Xid 109 after 1-5 min) is still in this mode; RT is opt-in (`BEER_DXR`). Validate the
  default on RE9, PRAGMATA, Onimusha, WWM, Stellar Blade, BoR, RE4.

### RE9 "compiling shaders" (~20 min) on every launch: game and Beer cache folders on a read-only NTFS mount (2026-11-11)
- **Symptom.** RE9 shows its shader compile screen on every launch; `[BD12] CreatePipelineLibrary(8975536-byte blob) ->
  0x887e0002` (DRIVER_VERSION_MISMATCH) each time.
- **Cause.** The 8.9 MB `shader.cache2` is vkd3d-proton's library from the Wine oracle runs (2026-11-08), so BD12 correctly
  rejects it. The game compiles ~40k pipelines, serializes a valid BD12 library and loads 22k+ pipelines from it, but never
  opens the file for writing (`BEER_PATH_WATCH=cache BEER_PATH_WATCH_WRITES=1`). The game folder
  (`/mnt/FE5007855007443D`) — and Beer's `BEER_CACHE_DIR` on `/mnt/56A4064AA4062CD5` — were mounted **read-only** by
  ntfs-3g at this boot ("NTFS partition is in an unsafe state ... hibernation or fast restarting"). RE4's shader.cache2
  (written 2026-11-10 before the reboot) shows Beer's write path itself works.
- **RE9 writes `shader.cache2` only at a clean exit** (quit from the game menu): `CreateFile(shader.cache2, GENERIC_WRITE,
  TRUNCATE_EXISTING)` right before ExitProcess. Runs ended by killing the loader (e.g. `systemctl --user stop`) never
  save it; the one clean exit before this happened while the folder was read-only. Verified 2026-11-11 00:56: a
  3,876,144-byte BD12 library was written.
- **Fix.** Not a Beer bug: shut Windows down fully (no Fast Startup/hibernation) so the partitions mount read-write, and quit
  RE9 from its menu once after a compile. Beer now warns at start-up when the pipeline-cache or translation-cache folder
  is not writable.
- **Separate, open: intermittent start-up hang** (2 of 9 launches): no present ever, a "DirectStorage W" thread spins in
  dstoragecore (SRW acquire/release + `GetQueuedCompletionStatus(0)`), its sibling sleeps in SleepConditionVariableSRW,
  the IOCP is empty and Beer's disk worker idle. SRW fast paths and CV code reviewed: look correct. `kill -USR1` now also
  prints BD12 lane serials and every D3D12 queue holding work (`bd12_com_debug_dump`) for the next occurrence.
- **New diagnostics.** `BEER_PATH_WATCH=<substring>` (CreateFile/NtCreateFile/MoveFile/DeleteFile on matching paths, with
  results), `BEER_PATH_WATCH_WRITES=1` (every open for writing). `BEER_BD12_PROF` now also splits submit time into
  submit-lock / vk-submit / reap / list-finish. Note: `BEER_BD12_SAMPLE=1` (SIGPROF sampler) stops RE9 before its first
  present (DirectStorage thread spins); don't use it with RE9.
- **RE9 start-up Xid 31 lead (2026-11-12):** all 5 Xid 31 since 11-10 are IDENTICAL: channel 0xd, `MMU Fault: ENGINE
  GR0_PBDMA0 HUBCLIENT_ESC faulted @ 0x0_04fa1000`, VIRT_READ, before the first frame. PBDMA = command fetch, fixed VA
  => the GPU fetches a command buffer / driver allocation that was freed or reset (allocator reset before its fence,
  Beer's internal cbs: zero fill batch, submit barrier, presenter). Next: log command-pool reset/destroy vs retire value.
- **RE9 intermittent start-up GPU fault (open, unattended task).** About 1 in 4 launches, during the start-up load: Xid
  69+32 / Xid 32 (invalid push buffer) / Xid 13 (compute exception, class c9c0), then device lost or a frozen load
  (DirectStorage worker spinning on a fence that never completes). Launch loops: root push + translation cache 3/7,
  root push without translation cache 0/5, per-draw 1/4, `BEER_DSTORAGE_CPU=1` 1/4 => not descriptor buffers, not the
  new default, not GPU decompression. Next: `BEER_VK_CHECKPOINTS=1` launch loop until a fault (dumped automatically on
  device lost) to get the faulting draw/dispatch and shader. Script pattern: scratchpad `re9loop.sh`.
- **RE9 + `BEER_BD12_MULTI_QUEUE=1`:** faults far more often (2 of 2 at start-up; a third run hung in game with Xid 109,
  earlier Xid 31). RE9 uses no async compute: lane 1 (compute) gets 0 submissions, lane 2 (copy) about as many as the
  direct lane, so multi-queue only moves DirectStorage copies. GPU checkpoints at the Xid 109 hang: both stages stuck in
  compute `43af4b32c66bb55f` (1x1x1, 64 threads, 21 loops, no atomics/barriers: loop bounds from buffers), i.e. it read
  bad or not-yet-written data. Reviewed and correct: held Waits become timeline-semaphore GPU waits, GetCompletedValue
  reads the timeline, all semaphore stages ALL_COMMANDS, non-main queues wait for heap zero fills. Still open; likely the
  same race as the single-queue start-up fault. Multi-queue is not a perf lever for RE9.

### Ghost of Tsushima: input, black lighting, raw-buffer SSBOs with UAV counters (2026-11-11, BD12Perf)
- **No key/mouse input in menus.** Log: `[INPUT] raw-input slots full`. GoT registers raw input for its splash window
  first (thread 7xxxxx), then for the game window (thread 29). WM_INPUT packets the splash window took but never read
  with GetRawInputData kept their slots (released only on that read); after 256 all input was dropped. Fixes (loader.c,
  generic): a packet is also released when its thread takes its next message (`t_unread_raw_input`); when the slots are
  full the oldest queued WM_INPUT of any kind is reclaimed; WM_INPUT is posted to the target window's owner thread.
- **Title screen: grass missing, sword black/untextured.** G-buffer was right (`BEER_BD12_CAPTURE_RT`), the lit image
  black: the tiled lighting compute (`87d223eb6ca731fe`, 160x90) and its helpers never ran — `[BD12 DROP]
  dispatch(no pipeline)`, thousands per minute. Root push refused UAVs with hidden counters (`BEER_DXIL_VERBOSE` now
  prints `[DXIL] UAV uN refused: kind=12 counter=1 root-layout=1`), and the per-draw fallback then failed on 64-bit raw
  loads from an unbounded raw-buffer array (dxil-spirv needs SSBOs; bindless arrays stayed texel buffers). Also found:
  `CreateUnorderedAccessView` ignored the counter resource entirely (per-draw counters were a dummy binding).
- **Storage-buffer mode (`BEER_BD12_SSBO=1`, opt-in):** raw/structured heap views are SSBO descriptors in the mutable
  heap, base aligned down to minStorageBufferOffsetAlignment. Each CBV/SRV/UAV heap carries 16-byte metadata per slot
  (`{offset, size}` of the view inside its SSBO; the UAV counter's GPU address = counter resource VA +
  CounterOffsetInBytes), kept in the heap's descriptor buffer and bound as set 3 binding 0 (descriptor inside the same
  descriptor buffer at `meta_desc_offset`). Root-signature translation emits SSBOs with dxil-spirv's offset buffer
  (`BINDLESS_OFFSET_BUFFER_LAYOUT {0,0,2}`, `SSBO_ALIGNMENT`) and counters through
  `PHYSICAL_ADDRESS_DESCRIPTOR_INDEXING {2,1}` (counter binding = same slot, set 3, BDA). Descriptor records gained
  `flags` (BD12_DESC_FLAG_UNTYPED, also on null raw/structured views -> null SSBO) and `counter_va` (record stays 128 B).
  Result: GoT title renders correctly (grass, textured sword), no dropped dispatches, no Xid, ~260 fps at the title.
  Next: validate on RE8/RE9/RE4/PRAGMATA, then make it the default (RE9's earlier per-draw SSBO test failed only for
  lack of the offset emulation this adds).
- Also: compute pipelines get the whole 32-word push block for bindless arrays on the per-draw path (was 4 words per
  stage); GoT saves imported from the Windows user MSI into the default prefix
  (`Documents/Ghost of Tsushima DIRECTOR'S CUT/76561197960271872/`).
- **Open: GoT hangs entering gameplay in SSBO mode (Xid 109).** GPU checkpoints: both stages stuck in compute
  `524c7c2e7e8bd58d` (repeated 1x1x1 dispatches, 512 threads, 17 loops, workgroup arrays, subgroup ops, raw buffers
  through SSBOs with the offset table, 64-bit raw loads). Same with `BEER_DSTORAGE_CPU=1`, so it is GoT's shader, not
  DirectStorage GDeflate. It never ran before SSBO mode (64-bit raw loads failed translation, dispatch dropped), so the
  hang is either wrong SSBO data (offset/size/alias handling) or a separate issue in a newly-running shader. Next: run
  RE8/RE9 with `BEER_BD12_SSBO=1` to validate the offset path on known-good games, then capture this dispatch's
  inputs (`BEER_BD12_CAPTURE_CS=524c7c2e7e8bd58d`, heap metadata) and replay its loop bounds.
- **Manager:** a child loader that presents no frames while its parent does (GoT's crs-handler) is now treated as a
  helper and hidden, instead of hiding the game as a "launcher". New launch option "Storage-buffer descriptors
  (experimental)" (`BEER_BD12_SSBO=1`).
- **RE8 with `BEER_BD12_SSBO=1`:** played through several areas incl. the castle: no visual issues, median 159 fps, no
  drops or Xid. Validates the SSBO offset path on a known-good game.
- **RE9 with SSBO mode crashed in dxil-spirv:** `[DXIL] Fatal, detected infinite loop.` then abort() (cfg_structurizer
  `process_switch_blocks`). Shaders with 64-bit raw loads now convert fully and reach the structurizer for the first time.
  - Upstream dxil-spirv master (7506dc1, 2.78.0, 66 commits after Beer's 8434b06 / 2.75.0) built at
    `/mnt/hdd2/beer-tools/dxil-spirv-new/build/libdxil-spirv-c-shared.so.2.78.0` (git worktree of third_party/dxil-spirv). With
    `BEER_DXIL_SPIRV_LIBRARY=<that>` RE9 runs in SSBO mode: no structurizer abort, root push 600/600 compute
    pipelines, no Xid; user: "works fine". In-game fps vs the 62 fps baseline not measured yet.
  - Safety net (d3d12_dxil_translator.c): conversions run with a per-thread SIGABRT jump (`guarded_converter_run`), so
    a dxil-spirv abort fails that one shader (`[DXIL] dxil-spirv aborted during conversion`) instead of the game.
- **Next session:** measure RE9 SSBO fps at the usual spot; retry GoT gameplay with the new dxil-spirv (its hang in
  `524c7c2e7e8bd58d` may be the same structurizer weakness miscompiling rather than aborting); then switch
  third_party/dxil-spirv to the new revision and make SSBO mode the default after RE4/PRAGMATA checks.

## 2026-11-16 Mod API v1 (general mods: overlay boxes, hotkeys, memory) + RE8 enemy-health example

Symptoms and keywords: mod API, mods page, beer_mod SDK, overlay_box_set, hotkey_add, mem_find, mem_read_batch,
mem_resolve, unknown scan OOM, scan RSS jump, mod box not drawn, overlay "n" instead of newline, "?????" in overlay.

- **What exists:**
  - Docs: docs/mod-api/ (README.md quick start + manifest, sdk.md, protocol.md).
  - SDK: mods/sdk/beer_mod.
  - Manager: manager/mods_page.py (per-game enable, settings panel from mod.json, logs at ~/.beer/logs/mod-<id>.log); user verification confirms the Mods UI is functional.
  - Example: mods/examples/re8-enemy-health (installed to ~/.beer/mods on first manager start).
  - Loader commands: overlay_box_* (9 mod boxes, overlay slots 3..11), hotkey_*, mem_read_batch, mem_resolve,
    mem_modules, mem_find.
- **Fixed during bring-up:**
  - `beer_json_string` dropped the backslash of every escape, so `\n` arrived as `n`. It now decodes \n \t \r \b \f
    \uXXXX (surrogates to UTF-8). The overlay font is ASCII: each non-ASCII character is folded to one `?`.
  - Mod box invisible after a remove/re-create: box serials restarted at 1, so both renderers' per-slot upload caches
    (vulkan_post.c, vulkan_presenter.c) skipped the upload. Serials are now global (`render_box`).
  - Unknown-value scan of RE8 snapshotted 1.96 G floats (7.8 GB of reserved, never-touched anon memory; RSS 2.7 to
    8.7 GB, the cap is 9 G).
    - Scans now skip unpopulated pages via /proc/self/pagemap. Kept: present+exclusive, swapped, file/shared.
      mincore() is not usable: earlier /proc/self/mem reads map the zero page.
    - Result: 381 M values, 1.2 s, about +1.4 GB file-backed. The i64 exact scan went from 3.6 s to 0.9 s.
    - Next-scan skips chunks with no live bits.
  - `mem_find`: up to 256 qwords in one pass (0.3 s on RE8). It does NOT touch the scan session, so mods can find
    objects by header without wiping the Memory window's scan.
- **RE8 enemy-health learn flow:**
  - Keys: F8 = unknown scan / "went down", F6 = "unchanged", F7 = forget. Finishes at <=200 candidates.
  - The header search uses mem_find over every pointer-like qword up to 0x400 before each candidate (exe-only while
    there are >24 candidates).
  - Simulated at the title: 212 M down to 3 candidates in 6 steps, under 2 s each.
  - **Not yet verified on a real enemy.** If RE Engine headers are heap pointers, the learned layout lasts one session
    (data.json `header_rva` is null). That needs a stable fingerprint.
- RE8 75 s gate clean after the changes (re8_modapi4.log).
- **Superseded the same day by RE Engine reflection** (user: "the actual tool immediately shows health as soon as an
  enemy loads in"). mods/libs/reengine.py (optional helper library, outside the core SDK; manager adds mods/libs to PYTHONPATH) + docs/mod-api/reengine.md decode the TDB in the exe image.
  - RE8: TDB v69 at re8.exe+0x8ee2830 (a second copy at +0xc4f7dd0), found with mem_find on magic|version<<32.
  - Header: counts at +0x0c types / +0x14 fields / +0x18 type-impl / +0x1c field-impl, string-pool size at +0x50.
    Tables at +0x60 types (80 B), +0x68 type-impl (48 B: name, namespace offsets), +0x80 fields (8 B),
    +0x88 field-impl (12 B: attrs<<16, field type in the low 18 bits of b, name), +0xc8 string pool.
  - Type entry: index:18 | parent:18 | declaring:18; impl index = bits 100..117 (exactly 25195 distinct, the
    impl count); size at +0x14; +0x48 = runtime object info, whose first qword = &types[k]. Live objects hold the
    object-info pointer at +0.
  - Field entry: declaring:18 | field-impl:18 | offset at bit 38 (bytes, add the 0x10 object header).
  - Dead ends: identity type->impl mapping, a murmur3 hash of names, and type-index-based field decoding all failed.
  - Enemy health: app.DamageController (+0x10 owner via.GameObject, +0x48 app.HealthInfo {MaxHealth +0x10, Health
    +0x14}). The GameObject name string is at +0x28 (em* enemies, pl* player, ri* pooled props). The mod looks these
    up by name and refreshes every 1 s, with no learning.
  - mem_read raised to 64 KiB. The SDK installs SIGTERM/SIGINT handlers plus an atexit cleanup in Mod.__init__, so
    the manager's Stop removes boxes and hotkeys even while a mod is starting.
- **PENDING 0n (user, 2026-11-16, before committing the mod API):** mods should be distributed as a custom-extension
  zip (e.g. `.bmod`), not live inside the code base.
  - The manager installs a package by unpacking it into ~/.beer/mods/<id>.
  - The RE8 enemy-health example and the helper libraries (mods/libs, e.g. reengine.py) should become such packages
    instead of folders in the repo.
  - Shared helper libraries (mods/libs, e.g. reengine.py) MAY stay in the code base (user leaning, 2026-11-16).
    They ship with Beer and are on every mod's PYTHONPATH; only the mods themselves become .bmod packages.
  - The user will revisit this before the commit.
  - Confirmed working in game 2026-11-16: the reengine-based RE8 enemy health display.
- **0n implemented 2026-11-17 (GUI not yet checked by the user):**
  - mods/sdk/beer_mod/package.py has pack/check/install/uninstall plus a CLI (`python3 -m beer_mod.package`).
  - The manager Mods page imports the same module and adds "Install mod…" (a *.bmod file dialog), drag-and-drop of
    .bmod files, and a per-mod Remove button with confirmation (it also drops the mod from mods-enabled.json).
  - Installing a running mod's update stops it, waits up to 2 s so its exit cleanup finishes, then restarts it for
    the running games.
  - Install is staged (.install-<id>-*, skipped by discover) and keeps settings.json/data.json. It rejects absolute,
    `..` and link entries, a missing or invalid manifest or entry, and more than 2000 files or 256 MB.
    Zip-slip/abs/link/bad-id/no-entry cases were tested.
  - mods/examples and install_examples() were removed from the repo. The RE8 mod source now lives in
    /mnt/hdd2/beer-mods/src/re8-enemy-health, built as /mnt/hdd2/beer-mods/re8-enemy-health-2.1.bmod. Shared libs
    stay in the repo under mods/libs.

## 2026-11-17 Sekiro FPS unlock mod + mem_aob (array-of-bytes search)

Symptoms and keywords: Sekiro 60 fps cap, frame limiter, fps unlock, AOB scan, find_pattern, mem_aob, on_exit,
on_settings_changed.

- **Launching Sekiro:** the library entry uses PREFIX=sekiro and BEER_STEAM_API_MODE=compat. With the default prefix
  it exits with "Protection initialization failed".
- **The cap:**
  - Measured 59.9 fps with Beer's limiter off.
  - 1117 copies of the f32 1/60 exist in memory. Writing the 6 copies in the exe image gave 143.9 fps; the heap
    copies did nothing.
  - The cap is sekiro.exe+0x11ab550: the immediate of `C7 43 18 89 88 88 3C`, i.e.
    `mov dword [rbx+0x18], 1/60`, the frame-pacing object's target frame time.
  - The instruction re-runs during play, so patching it changes the cap live.
- **Mod:**
  - Source /mnt/hdd2/beer-mods/src/sekiro-fps-unlock, package /mnt/hdd2/beer-mods/sekiro-fps-unlock-1.0.bmod.
  - Finds the site with "44 88 6B 14 C7 43 18 ?? ?? ?? ?? 4C 89 AB" (+7) and writes 1/target.
  - Verified at the title: 144 gives 143.9, a live settings change to 90 gives 89.9, 0 (off) gives about 1000, and
    SIGTERM restores 59.6.
  - Not verified: game speed above 60 fps in gameplay.
- **New generic pieces:**
  - Loader mem_aob {pattern with ??, module, limit}; it searches read-only code too.
  - SDK game.find_pattern, @mod.on_exit (runs once; skipped when the game is gone) and @mod.on_settings_changed
    (polls settings.json mtime every 1 s).
- The library entry for Sekiro has Beer fps_limit 120, which applies on top when launched from the manager.

- **PENDING 0o (user, 2026-11-19):** RE9 path tracing is still slow and noisy compared with Proton and Windows.
  Queued after the Stellar Blade DXR work.

## 2026-11-19 DXR: local root signatures + collections. Stellar Blade starts with DXR on (user: "works perfectly")

Symptoms and keywords: "RayTracingDevice->CreateStateObject failed (D3D12RayTracing.cpp:359)", libraries=0,
EXISTING_COLLECTION, local root signature, shader record, UE5 ray tracing.

- **Cause:** UE5 makes one COLLECTION state object per shader (raygen, miss, hit group), then a RAYTRACING_PIPELINE
  built only from EXISTING_COLLECTION subobjects. Beer required a DXIL library in the same state object and had no
  local root signatures.
  - UE's local root signature: root SRV t0/t1 space 2 plus 4 root constants b0 space 2. The raygen's is empty.
- **Implemented:**
  - bd12_com.c dev_create_state_object:
    - local root signatures are converted to BeerD3D12LocalParam, with appended table ranges resolved;
    - SUBOBJECT_TO_EXPORTS associations are explicit per export; NumExports=0 and unassociated signatures become the
      default;
    - EXISTING_COLLECTION merges the collection's libraries (deep copy of exports), hit groups, locals and configs;
      the collection is recognised by either of its vtables (collection_desc).
    - Not yet supported, and logged: DXIL-defined associations (type 8), collection export lists, and static
      samplers in local root signatures.
  - d3d12_dxil_translator.c: beer_d3d12_dxil_translate_library takes a local-signature lookup per entry point.
    - It calls dxil-spirv add_local_root_constants/_descriptor/_descriptor_table (begin/end).
    - Local table registers become heap accesses (set 1, binding = heap class, use_heap), and
      BeerD3D12RtShader.uses_heap is set.
  - bd12_rtpipe.c:
    - the entry name goes through the export rename, then an association, then a hit group containing it, then the
      default;
    - with uses_mirror, the layout includes the mirror set and the dispatch binds it even with 0 bindless words.
  - The shader-record layout is D3D12's; the 32-byte Vulkan handle equals the identifier size. Root descriptors are
    buffer device addresses (BD12 VAs are vkGetBufferDeviceAddress). Table handles >> 7 give heap indices
    (handle = heap window + index*128).
  - BEER_DXR_DUMP now also prints EXISTING_COLLECTION, DXIL_ASSOCIATION, STATE_OBJECT_CONFIG, PIPELINE_CONFIG1 and
    NODE_MASK.
- **Result:**
  - SB builds its pipelines from collections ("3 local root signatures") and no longer aborts.
  - One unattended run reached device lost about 2 minutes in, with no ray dispatch ever issued, so it was not the DXR
    path; the Xid was lost to a reboot.
  - The user then played and saw no device loss: "works perfectly".
  - Not yet run after these changes: the RE8 gate and the RE9 smoke check (they share the RT translator).

## 2026-11-19 RE9 path tracing: findings + AS builds no longer drained (PENDING 0o, partly)

Symptoms and keywords: RE9 path tracing slow, noisy, 25 fps against Proton ~60 rendered (120 with FG), DLSS Ray
Reconstruction, low GPU power, BLAS refit, CmdBuildAccelerationStructures barriers, GPU PROF copy-buf 16 ms.

- **New diagnostics:**
  - NGX logs every CreateFeature (id/name/render->output/result) plus evaluation counts (1 SR, 11 FG, 13 RR).
  - [BD12 FPS] appends rays/dispatches per frame when DispatchRays is used.
  - GPU PROF tags buffer copies by kind: 0x<src heap><dst heap><src host><dst host><log2 size>.
  - GPU PROF gives AS builds their own entries ("as-build", 0x<1 TLAS/2 BLAS><update><descs>) and AS copies
    ("as-copy"). Builds used to be charged to the op before them: the bogus "16 ms upload->default copy" was
    really the BLAS refits.
- **Findings:**
  - RR is created (feature 13) and evaluates fine, so it is not missing.
  - The render size follows the game's DLSS mode: Ultra Performance 853x480, Performance 1280x720, Balanced
    1485x835 at 1440p.
  - RE9 PT uses inline ray queries (0 DispatchRays) and no NVAPI RT extensions (no GetRaytracingCaps, SER or OMM
    queries).
  - VRAM 11.7/13.7 GB with no fallback; the CPU is not saturated; there is no async compute; cross-queue waits are
    not held (they pass once the signal is queued).
  - GPU at P0 2700 MHz but 97% busy at only 123 W of 285.
  - Per frame (profiler, ~48 ms GPU): ~240 BLAS update builds (~13 ms serialised), PT dispatch bcc3d56fa7bc6c
    5.7 ms, dispatch-ind 76ec92b1acd9b4 2x1.9 ms, ~58 clears 3.4 ms, dispatch f36486d2503cea ~790x, plus a long
    tail.
  - Barriers per 2 s window: 24.8k, of which 3.2k are full drains (~85 per frame; sources not yet split:
    aliasing, AS copies, COMMON transitions).
- **Fix (now default):**
  - bd12_state_sync adds the AS build stage plus AS read/write to the UAV/SRV/CBV/index states, and maps
    RAYTRACING_ACCELERATION_STRUCTURE (0x400000). Buffer UAV barriers include AS_WRITE.
  - bd12_cmd_build_as no longer drains before and after every build (BEER_BD12_AS_BARRIERS=full restores it).
  - RE9 PT: 25 -> 27-33 fps, power 123 -> 167 W, GPU utilisation ~62%. No visual change (user).
  - RE8 80 s gate OK (title, 139-172 fps). RE8 RT gameplay and Stellar Blade were not re-run with it.
- **Next (proposed):**
  - Wine/vkd3d-proton oracle run at the same spot: per-shader GPU times + VKD3D_SHADER_DUMP_PATH SPIR-V of
    bcc3d56fa7bc6c / 76ec92b1acd9b4 / f36486d2503cea, diffed against Beer's translation. This should cover both
    the slowness and the noise (RR works, so suspect PT shader translation).
  - Batch consecutive AS builds into one vkCmdBuildAccelerationStructuresKHR, as vkd3d-proton does.
  - Split the ~85 full drains per frame by call site.

## 2026-11-19 Frame breakdown: three modes (passes / + compute / every draw and dispatch)

Symptoms and keywords: frame capture, frame breakdown, gfx_frame_capture mode, compute outputs, per-draw capture,
CmdBlitImage driver crash.

- **Protocol:** gfx_frame_capture {dir, mode: "passes" (default, unchanged) | "compute" | "all"}.
  - All steps share one counter (g_step_seq), so render passes, draws and dispatches sort in recording order.
  - Files: rt####_a<i>_… (colour), rt####_dp…_l… (depth), cs####_u<reg>_… (compute UAV image).
- **compute mode:** after every dispatch (root-push, per-draw and indirect paths), bd12_capture_dispatch_step walks
  the root signature's UAV table ranges into list->heaps[0] descriptors (BD12_DESC_UAV_IMAGE), up to 8 images,
  saved at half size.
  - Not seen: SM 6.6 heap-indexed UAVs and root UAVs (buffers).
- **all mode:** every draw ends its rendering scope (bd12_capture_draw_step). The pass capture then records the
  bound colour targets at quarter size; no depth.
  - The reduction is a GPU blit into a temporary image, freed after the readback. Formats without BLIT_SRC/DST fall
    back to a full-size copy: blitting such a format crashed the NVIDIA driver (libnvidia-glcore +0xdc41e5).
  - Budget: 3 GB / 4096 captures, so later steps are dropped once it is full.
- **Manager frame_window.py:** mode dropdown, Compute toggle, 240 px thumbnails in the grid, 2-minute wait in the
  all mode.
- **RE8 title test:**
  - passes: 2.5 s, 29 colour + 6 depth.
  - compute: 5.5 s, 45 colour + 14 depth + 21 compute (the HDR lighting buffer looks right).
  - all: 19.5 s, 1244 colour + 9 compute (the budget was likely reached).
  - Game back to 213 fps afterwards, no crash.
- **2026-11-19: ~/.wine is NOT a valid RE9 comparison.** It reports an AMD GPU (user; it also renders wrongly).
  - RE9 loads a different shader package there: vkd3d dump 2953x SM 6.2 + 214x SM 6.6, against Beer's 2224x SM 6.6.
    Not one DXIL program or ILDN name overlaps.
  - The only valid PT oracle is Steam Proton on NVIDIA. Steam launch option:
    `VKD3D_SHADER_DUMP_PATH=<dir> VKD3D_SHADER_CACHE_PATH=<empty dir> %command%`. A fresh cache dir forces the
    translation that dumps.
  - vkd3d dumps only on a translation, never on a cache hit (libs/vkd3d-shader/dxil.c).
  - Match shaders by the DXBC container hash at offset 4: identical blobs give identical hashes.

## 2026-11-22 RE9 GPU hang at launch (Xid 109 CTX SWITCH TIMEOUT), open

Symptoms and keywords: RE9 hangs ~35-60 s after every launch (title screen, no input needed), Xid 109, log stops
mid pipeline creation, "every launch hangs".

- **Trigger:** config.ini `RayTracingSetting=High`. The user's config changed on 11-20 from path tracing to RT High.
  - RT Off: no hang in 150 s. PT (11-19 runs): no hang.
  - Not a code regression: a0251a4 (11-18), 4220b3b (11-19), HEAD a6b478d and the working tree all hang. The
    uncommitted bd12_descriptors.c view-cache rework is innocent.
- **Hanging work (BEER_VK_CHECKPOINTS=1 + kill -USR1 after the Xid):**
  - Compute 406577c5b213a399, a 54x30 dispatch with 16x16 threads, never completes. It is an SDF ray march over a
    3D texture (t12) with loop counts from CBV b9 (table CBV): [1].w cascades, [3].w steps.
  - Skipping it (BEER_BD12_SKIP_CS, which now also covers indirect dispatches) moves the hang to indirect
    a8b1145dacee3dc9. 5bf717ae91f17ef4 is a sibling.
- **Ruled out (still hangs):**
  - BEER_BD12_AS_BARRIERS=full, BEER_BD12_ROOT_PUSH=0, BEER_BD12_SSBO=0, BEER_DXIL_LEGACY_STRUCTURIZER=1,
    BEER_BD12_UAV_BARRIER=full, BEER_DSTORAGE_CPU=1.
  - Indirect args are sane (BEER_BD12_IND_ARGS=1 ring, dumped on USR1): 6288, 50296 groups.
  - Robustness2 is enabled. Zero-fill covers default heaps, sub-allocations and images.
- **Not informative:** BEER_BD12_MESH=0 / BEER_BD12_VRS=0 "fix" it only because RE9 then drops its whole DX12U path
  (no mesh pipelines, so no RT).
- **CPU-side CBV dumps (BEER_BD12_CB_DUMP=<hash prefix>)** do not reflect what the GPU reads: b9 shows
  zeros/ffffffff on dispatches that complete. The data is probably GPU-written or written later, so CPU reads of
  constants cannot find the bad input.
- **Next:**
  - A Proton/vkd3d dump of 406577c5 (RT High) to diff the SPIR-V. Proton currently does not start for the user.
  - Or capture the GPU-side b9/t12 contents with a GPU copy right before the dispatch, using BEER_BD12_SNAP_UAV-style
    tooling.
  - Check how RE9's RT High SDF volume (t12) is produced: streamed, compute-built or copied.

## 2026-11-23 RE9 under Beer vs Proton: path-tracing noise, turning stutter (open), notes

Symptoms and keywords: "PT is grainy / ghosting", "stutters when turning", "Proton doesn't stutter", "uses more
RAM/VRAM than Proton".

- **Path tracing noise/ghosting is the game's, not Beer's.** Proton 11 (same machine, RE9 run directly with
  `/WineDetectionEnabled:False`, prefix in `~/.local/share/Steam/steamapps/compatdata/3764200`) looks the same with PT.
  RT High through RT off look fine there. Checked in Beer before that, all correct:
  - Ray Reconstruction inputs: motion vectors (sign, 1.0x scale, current frame, also while turning 90-180 px/frame),
    colour, depth (same frame as albedo), roughness packed in normals.w, disocclusion mask (rain + puddle ripples).
  - CUDA view handles (format, depth-only aspect, GENERAL layout).
  - The final frame is clean when the camera is still.
  - New diagnostics:
    - `BEER_NGX_DUMP=<trigger file>` + `BEER_BD12_CAPTURE_DIR`: RR inputs/output of the next two evaluations
      (`BEER_BD12_CAPTURE_RAW=1` also writes the raw texels).
    - `BEER_NGX_NO_DISOCCLUSION=1` and `BEER_NGX_ROUGHNESS_PACKED=1` (test switches).
    - `BEER_CUDA_DIAGNOSTICS=1` (every view a DLSS kernel gets a handle for).
- **Proton now starts for the user,** so the RT High Xid 109 "Next" item above (a Proton/vkd3d dump to diff) is
  possible. Proton ran RT High without the hang.
- **Turning stutter (Beer only, open).** At about 80 fps, gameplay hitches of 25-35 ms (sometimes 50-90 ms) appear
  while turning into new areas.
  - Ruled out:
    - Pipeline compiles. Compile-at-create is already the default (pipeline libraries on): about 66k PSOs are
      built at create, and gameplay hitches carry no pso time.
    - GPU work. With `BEER_BD12_GPU_PROF_FRAME=20` no frame exceeds 20 ms; the GPU takes about 10.5 ms after
      submission for normal and hitch frames alike.
    - Fence event latency (`BEER_FENCE_LATENCY=<ms>`, new): the waiter sets events promptly.
    - Beer CPU cost. perf: Beer is about 6% of process CPU, RE9's own code about 70%.
  - Found and fixed on the way, not the cause: VirtualQuery parsed `/proc/self/maps` on every call (RE9's streaming
    thread). It now answers from the allocation table when the address is a VirtualAlloc region
    (`win32_virtual_memory.c`).
  - What a hitch looks like:
    - The main thread waits on fence event 0x60000252 (SetEventOnCompletion, value = completed+1).
    - The frame's Signal reaches the GPU 2-6 ms after that wait began. The frame is built late on the CPU.
    - perf with `-k CLOCK_MONOTONIC` against the timestamped `[HITCH]` lines (`BEER_BD12_HITCH=25` now prints the
      monotonic end time and the render tid): in hitch windows every job worker drops from about 50% to about 22%
      busy, and the render thread from 64% to 47%, with kernel time up. The threads are blocked, not working.
  - Next: log Win32 waits over 2 ms (object, thread, duration) and compare hitch frames with normal ones. Suspects
    are Beer's events, SRW/critical sections, WaitOnAddress, Sleep/yield wake latency, and the RE Engine job
    system's use of them.
- **Memory (to measure later):**
  - Process RSS is about 7.3 GB: about 3.1 GB of guest memory and about 3.5 GB of host anonymous memory (Beer +
    driver; malloc arena about 2.1 GB), with about 25k live VkPipelines.
  - VRAM is about 11.5 GB: heaps 9.9 GB, upload-in-VRAM 784 MB, pool gaps about 360 MB. The reported budget is about
    14 GB, and RE Engine sizes its streaming pool from the budget.

## 2026-11-23 Onimusha VRAM: upload cap always on, reserved resources on sparse residency

Symptoms and keywords: "runs out of VRAM", "Wine uses 9 GB", "16 GB not enough".

- **Budget is not the lever.** With `BEER_DXGI_VRAM_MB=11264` (a ~10 GB reported budget) the game's heaps still
  reached 10-10.5 GB.
- **Upload heaps in resizable-BAR VRAM:** 1.77 GB. The 1/16-of-VRAM cap only applied above 60% usage, but upload heaps
  are created while loading. The cap now always applies (`upload_memory_type`, bd12_device.c);
  `BEER_BD12_REBAR_UPLOAD_PRESSURE_ONLY=1` restores the old behaviour. RE8 (~128 MB) is under the cap.
- **Reserved resources were fully resident:** 1084 of them, 1.38 GB, while the game's tile heaps held 272 MB. They are
  BUFFERS (131 KB to 84 MB, a few 64 KiB tiles mapped each), mapped about 45 times a second while streaming.
  - Now sparse residency: `bd12_buffer_create_sparse` and, for textures, `bd12_image_create_sparse`. The image path
    requires the D3D12 standard tile shape and the same first packed mip; the mip tail and metadata are backed by
    private memory.
  - UpdateTileMappings becomes vkQueueBindSparse (`sparse_update_tile_mappings` / `sparse_update_buffer_tiles`).
    The bind waits for the lane's previous submission and signals the lane's retire timeline. The lane's next
    submission waits for it (`ComLane.sparse_wait`).
  - Mapped heaps are referenced by the resource. Vulkan features: sparseBinding, sparseResidencyBuffer/Image2D/3D,
    sparseResidencyAliased (only when the queue family has SPARSE_BINDING).
  - `BEER_BD12_SPARSE=0` restores fully resident.
  - Not handled: CopyTileMappings (still a no-op), packed-tile mappings (private memory instead).
- **Result (AMD spoof, same save):**
  - User overlay: 13.5-14.5 -> 13.1 (upload cap) -> 12.3 GB (sparse).
  - Process usage about 10.7 GB: heaps 9.85 GB, upload in VRAM 637 MB + 654 MB dedicated, about 1.5k pipelines.
  - The 5 s log now has `[DXGI] reserved resources: N live, X MiB fully resident; tile-mapped heaps: N, X MiB`.
- **Open:**
  - Stutter (as RE9; see the RE9 2026-11-23 notes).
  - Each tile mapping drains the lane once (bind waits for the previous submission). Batching binds per submission,
    or skipping the wait for pure new mappings, would cut that.

## 2026-11-24 Stutter, CPU placement, RE9/Onimusha GPU comparisons with Proton

Symptoms and keywords: "stutters when turning", "Proton is faster", "below 60 uncapped", "shimmering vegetation".

- **Wait recorder:** `BEER_WAIT_LOG=<trigger file>` (+ `BEER_WAIT_LOG_US`, `BEER_WAIT_LOG_SECONDS`) records every guest wait at
  or above the threshold once the file exists: handle, multi, sleep, cv, cs, srw-ex/sh, address, iocp, delay; start
  and duration in CLOCK_MONOTONIC microseconds. `loader.c` is built -mno-sse, so it uses integer printf only.
- **RE9 turning stutter:**
  - Not lock contention. Hitch frames are the main thread (which is also the render thread) doing 11-18 ms of CPU
    instead of ~6. The frame is submitted late and then waits for the GPU's full ~9 ms.
  - On an i7-12700K the main thread spent 12% of its time on E-cores (up to 72% in some hitches).
  - Fix: on hybrid CPUs, `SetThreadPriority` (a no-op before) keeps raised-priority threads on P-cores and releases
    them when lowered. The main thread and every thread that calls ExecuteCommandLists are kept on P-cores. Game
    threads reset to all cores at start (`win_thread_trampoline`). Switches: `BEER_PCORE_MAIN`, `BEER_PCORE_RENDER`,
    `BEER_PCORE_PRIORITY` =0. Result: 13 -> 9 hitches per 20 s.
- **RE9 Beer vs Proton:**
  - With identical work (FSR1) Beer matches Proton: in game 104.8 vs 104 fps (Beer at 83% GPU, Proton at 95-98%).
  - With DLSS selected, RE9 creates Ray Reconstruction (NGX feature 13) every frame under Beer, even with
    RayTracingSetting=Off. That costs ~2.6 ms (dldn swin transformer). Proton never runs RR (DLSS indicator), which
    explains its higher DLSS fps and its noisy PT.
  - The GPU profiler now marks cubin launches (kind "cuda", tag = FNV of the kernel name). Before that, DLSS time was
    charged to the dispatch recorded before it (the auto-exposure 1x1 pass looked like a 2.9 ms shader).
  - `BEER_NGX_NO_RR=1` (refuse RR creation) leaves RE9 rendering only text: not a usable fallback.
- **Ruled out for GPU cost:** `BEER_VK_ROBUST=0/2` (robustness off; changing it invalidates the driver shader cache),
  `BEER_BD12_QUERY_NOWAIT`, `BEER_BD12_TS_NORESET`, `BEER_CUDA_BARRIERS=0`, `BEER_BD12_MULTI_QUEUE=1` (works on
  Onimusha, no gain), `BEER_REFLEX=0` (+3 fps at most), `BEER_BD12_NO_MUTABLE=1` (+2 fps).
- **Onimusha swap stalls:**
  - Swap was full. A 118 ms hitch had 1112 major faults on the main thread.
  - Beer's MF decode ffmpeg used 910 MB and 72 threads for a 17 MB 4K H.264 clip, and two ran at once.
  - Now `-threads 4 -filter_threads 2 -vf scale=threads=2` (`BEER_MF_DECODE_THREADS`): about 560 MB and about 10
    threads. ffmpeg 8's CLI still buffers several 12 MB frames per stage (single-threaded about 430 MB); going lower
    needs libav* directly.
- **Onimusha shimmering vegetation:**
  - The DLSS ratio override (82.6%) was applied to the DLAA optimal-settings query. DLSS was created for 2116x1190
    while the game rendered 2560x1440 ("RenderSubrect must match Creation time res").
  - The override now skips PerfQualityValue 5 (DLAA).
  - The game's settings had been reset to DLAA / FG off by the AMD-spoof test runs.
- **Onimusha Beer vs Proton (same save and spot, Proton with PROTON_ENABLE_NVAPI=1, prefix compatdata/2638890 with
  the GSE save copied):**
  - DLAA preset M, RT High: Beer 58-61 fps (GPU 73-88%), Proton 80 (99%).
  - DLAA, RT off: Beer 62.5 (97%).
  - FSR NativeAA, RT off: Beer 71 (93%), Proton 95 (95%).
  - So Beer's GPU frame is about 30% heavier in Onimusha. That is not DLSS, RT, Reflex, async queues, the mutable
    format flag or the upload cap.
  - Title-screen GPU time: root push 2.62 ms, legacy descriptors (`BEER_BD12_ROOT_PUSH=0`) 2.37 ms (+10% fps). In
    game the legacy path is CPU-bound (59.9 fps, GPU 67-71%).
  - Next: a per-pass GPU comparison against vkd3d-proton (a timestamp layer usable under both), and the GPU-side cost
    of root push.

## 2026-11-24 Performance pass: -O2 loader core, bench script, MF frame copy (Onimusha)

Continued in [docs/performance-progress.md](docs/performance-progress.md), which is now the place for performance work.

- **Loader core now builds `-O2`** (`OPT ?= -O2 -fno-omit-frame-pointer -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks`;
  rollback `make clean && make OPT=-O0`). It was `-O0` for loader.c and most of platform/*. Statics only referenced from
  inline asm needed `__attribute__((used))` (g_impl_targets, g_impl_real, beer_trace_log/ret, unwind/raise helpers).
  Validated: smoke-cli, vkclear.exe, test-native-loader/sync, test-ki-dispatcher, Onimusha 5 x ~60-100 s runs, no crash.
  NOT yet validated on RE8/RE9/WWM/others.
- **`tools/bench.sh`**: launch, measure N s (Enter, or `BENCH_DELAY=<s>` when stdin is not a tty), summary in
  `~/.beer/bench/summary.txt` (+ `<name>.log/.window`). Onimusha spot, same area: ~71-81 fps run to run (noise ~5 fps).
- **`BEER_BD12_SAMPLE=1` crashes Onimusha at startup** (guest SIGSEGV, deterministic; also with an -O0 loader.o): not caused
  by the -O2 change. Use `BEER_PROF_SAMPLE=wait` + SIGUSR2 twice instead (start after load, dump /tmp/beer-prof.txt).
- **Onimusha steady state (not GPU-bound, GPU ~68% busy):** ~80 fps, per frame ~640 barriers (58 full ALL_COMMANDS), 92 render
  passes, ~3300 view creates, ~7000 descriptor copies, 10 ExecuteCommandLists. Samples: ~70% guest code, ~20% libc, ~5% loader,
  ~4% driver. pso= stays 3-6 s per 2 s window in steady state (background compile threads; not yet explained). RAM ~12.7 of 15 GB,
  swap 3.7 GB in use during the run.
- **MF video frames were copied twice** (fread -> frame_data, then malloc+memcpy in mf_sample_create_ex; ~12 MB/frame at 4K).
  Now read straight into the sample's own buffer (`mf_sample_create_impl(adopt)`). `make test-media` does not link (pre-existing).

- Later 2026-11-24/25: MF decoders now start on first read, rewinds of unread readers keep the decoder, stale `/tmp/beer-mf-decode-*`
  files are swept by owner pid, `BEER_MF_HWDEC=1` opt-in GPU decode. Details and measurements: docs/performance-progress.md.

## 2026-11-30 Phantom Blade Zero (UE5, Voices38 crack): boots and plays; ray tracing still hangs

Launch path (all fixed, game reaches gameplay with RT off):
- **Guest debug registers**: the crack arms DR3 in TLS callback 8 and redirects from its SEH handler. perf breakpoints need
  perf_event_paranoid <= 2 (machine has 4), so NtSetContextThread(CONTEXT_DEBUG_REGISTERS) arms Dr0-3/Dr7 through a forked
  ptrace helper (PR_SET_PTRACER, POKEUSER u_debugreg); hits (SIGTRAP TRAP_HWBKPT) dispatch as EXCEPTION_SINGLE_STEP.
  BEER_DR_TRACE, BEER_DR_WATCH=<hex> (+BEER_BP) for a Beer-owned write watch.
- **Unwinder**: offset == SizeOfProlog is no longer "in prolog" (a breakpoint on byte 0 of a zero-length-prolog function
  skipped its handler). Unwind tests updated.
- **PE headers copied page-granular** (PBZ.exe: SizeOfHeaders 0x400, section table ends 0x408; .v38 lost its Characteristics
  and the entry page was PROT_NONE).
- LoadLibraryA/W("") fails with 126; NtQueryVirtualMemory above 0x7FFFFFFEFFFF returns STATUS_INVALID_PARAMETER (the
  crack's VA walk looped at 0xFFFFFFFFFFFFFFFF).
- **Synthetic system modules report MEM_IMAGE** (kernel32/ntdll/...): the protection's integrity check poisoned its keys on
  MEM_PRIVATE and crashed later. NtQSI class 76 (SMBIOS, RawSMBIOSData) added; SMBIOS table now has chassis (3) and
  processor (4) structures. SetupDiGetDevicePropertyW (DEVPKEY_Device_Driver*) implemented.
- **D3D12**: OPTIONS9 AtomicInt64OnTypedResource (UE5 SM6 preflight "atomic64"); CreateRootSignature accepts DXBC RTS0 blobs
  (XeSS shipped them; an escaping runtime_error aborted the game); RtlAdd/Grow/DeleteGrowableFunctionTable.
- Compatibility modules fall back to any free slot below 4 GiB (0xF0000000 range was taken: xinput1_4 delay-load failed).
- Diagnostics added: [UE] assert message (RaiseException 0x4000 FAssertInfo), BEER_CXX_THROW_TRACE (MSVC throw type +
  what()), BEER_DUMP_IMAGE_AT_FAULT / BEER_DUMP_IMAGE_ON_RAISE, BEER_BP_STEP + BEER_BP_STEP_RING (ring-buffered
  single step), BEER_WATCH_PROT, BEER_VQ_TRACE, host module + backtrace in [SEH] first-pass lines.

Rendering / memory:
- **Attachment-less draws used a 1x1 render area** -> Nanite hardware raster (near, large triangles) drew nothing; terrain and
  rocks around the player vanished with camera turns. Now the max framebuffer size (16384 cap). User verified fixed.
- BC footprints rounded to 4x4 blocks (UE's block-alignment checks); buffer<->image and compressed image copies clip to the mip.
- Memory: shader translation cache drops SPIR-V idle 30 s above BEER_SHADER_CACHE_MB (512) and reloads from the disk cache;
  the in-memory VkPipelineCache is replaced past BEER_BD12_PIPELINE_CACHE_MB (512). PBZ ~10-11 GB -> ~5.6 GB.
- BEER_BD12_OCCLUSION_VISIBLE=1 diagnostic (every occlusion query reads visible).

Ray tracing (NOT working yet; RT left off in the user's GameUserSettings):
- Done: DXR library SM 6.6 heap SRV/UAV/TLAS access (mirror binding 6 = TLAS array, binding 7 = raw/structured as SSBO; RT
  libraries retry whole with storage buffers for 64-bit raw access); translator lock no longer held for library translation;
  persistent RT pipeline cache `BEER_CACHE_DIR/rtpipelines-<exe>.bin` (saved every 30 s; BEER_RT_PIPELINE_CACHE=0 off), needed
  because PBZ's boot probe keeps RT off unless a sampled RT PSO creation takes < 500 ms (pbz.PSO.RayTracingProbeHitMs);
  RT vkDestroyPipeline takes the cache lock exclusively (NVIDIA crashed destroying cache-hit pipelines during creations);
  ID3D12Device7::AddToStateObject (merge as existing collection).
- Open 1: GPU hang at DispatchRays #2 (76544x1x1) = InjectShadowedDirectionalLightRGS (volumetric fog: one ray query +
  RWTexture3D write through mirror binding 1). OcclusionRGS (ray queries + TraceRay) completes. Ruled out: barriers (full
  drains still hang), TLAS instances (31, all valid built BLAS), TLAS layers (5 per frame, 4 empty, all built), misaligned
  SSBOs. BEER_DXR_SKIP=RayGen_10f2bbcd4a2a2d6f avoids it. Next: that shader's 3D UAV descriptor / its inputs.
- Open 2: AddToStateObject results get new shader identifiers; D3D12 keeps the parent's valid. First dispatch with a grown
  pipeline loses the device. Needs pipeline libraries + VK_EXT_pipeline_library_group_handles or identifier remapping.
- Repro without gameplay: RT saved on (gq.Ind.RayTracingQualityLevel>0, bRTBootReplayCompleted=True) -> title screen
  dispatches rays. RT diagnostics: BEER_DXR_NAMES, BEER_DXR_DUMP=<dir>, BEER_DXR_TLAS_LOG, BEER_DXR_SKIP, BEER_VK_CHECKPOINTS
  (+BEER_BD12_TLAS_CHECK), BEER_DXR_SBT_CHECK (unfinished: the game stalls once captures run).

Also: the shader cache drive /mnt/56A4064AA4062CD5 filled to 100% (driver and RT caches failed silently); a stray 0-byte
file `e` appeared in PBZ's platform/steam during these runs (likely the same path bug as the earlier `/` file). Not committed.

## 2026-12-01 Forza Horizon 6: D3D12 initializes; startup can deadlock in the guest scheduler

- **Current status:** After the WinRT `HSTRING` layout fix in `platform/win32_native_info.inc`, FH6 reaches window creation,
  BD12 device and command queue creation on the RTX 4070 Ti SUPER. Some runs also record graphics/compute pipeline and tile
  mapping work. No observed `CreateSwapChain` or `Present`; no boot fix yet. An intermittent early crash (~8 s) is separate
  from the timed-out runs and remains unclassified.
- **Confirmed wait cycle** (baseline runs y2/y4): render lane 1 waits for shader task X (class 2, running on lane 6);
  X waits for task I (running on lane 5); I waits for task T (class 3, queued in Q1). Lane 3 is not bound yet, and Q1's
  only normal consumer, lane 6, is blocked inside X. Lane 5's wait path reprioritizes T but does not execute it inline.
  Lanes 7/8 consume the separate Q2, which was empty. The cycle does not require a lost host semaphore wake.
- **Startup ordering:** Render proc `0x1428e1aa0` calls slot `+0x298` before `+0x280`. In the cycle, `+0x298` enters
  `0x14285c760` and waits on a future at `0x143510c43` (return RVA `0x3510c48`). Lane 3/4 startup (`0x1435d1fe0`)
  is reached via `+0x280` only afterward; the game thread is still waiting for the render-ready semaphore. Forcing
  lane 3/4 startup early faults at `0x14357f591` because the singleton at `0x14a98f280` has not been constructed.
- **Scheduler landmarks for this build:** Singleton pointer at image RVA `0xa936be8`; lane TIDs at scheduler `+0x2680`
  (`0xffffffff` = unbound). Q1 is scheduler `+0x90` (count `+0xf0`; labeled `queue0` by the dump); Q2 is `+0x108`
  (count `+0x178`). Init `0x14309e3f0` explicitly creates one worker each for lanes 6, 7 and 8, not a CPU-count-based pool.
  Task `+0x30` holds the lane/class; bytes `+0x34/+0x35` were `00/04` for queued T and `03/04` for running X/I.
- **Other stall states:** Baseline y1 had lane 6 idle and a different render wait (return RVA `0x16bbee6`);
  y3/z2 did not yield the same render-thread snapshot. The cycle above does not explain every run.
- **Extra-worker experiment, not a fix:** A forced duplicate of the lane-6 proc (`BEER_FORCE_THREAD=0x143096f80@12`)
  started in all three ~50 s runs. The snapshots no longer showed Q1 backlog; in f1, lane 5 returned to its timed event
  wait, but lane 6 was still sleeping inside X and render still waited at RVA `0x3510c48`. The snapshots are consistent
  with movement past T, but do not prove which worker ran it. None reached swapchain creation.
- **Resume with:** Trace why class-3 T lands in Q1 (enqueue `0x14309a090`, reprioritize `0x143094530`); inspect the
  new wait after the extra-worker experiment and the alternate wait at RVA `0x16bbee6`. Check whether the allocator-pressure
  guard on lane 6's nested-wait pump (`0x14309f0e0`) differs from Windows; the reason Windows avoids the cycle is unverified.
  Validate any fix in several 60–110 s runs and confirm actual swapchain creation and presentation.
- **Diagnostics:** SIGUSR1 with `BEER_THREAD_DIAGNOSTICS=1`, `BEER_STACKS_RAW=26,52,58`, and `BEER_DUMP_SCHED_Q=1`.
  `BEER_DUMP_GUEST_PTR=a936be8:40,2680` uses hex arguments; use an early arming delay and an expected-byte guard for
  `BEER_BP` on the packed image. Logs: `/tmp/beer-fh6-y[1-4].log`, `/tmp/beer-fh6-z[1-3].log`, and
  `/tmp/beer-fh6-f[1-3].log`. Temporary diagnostics and the stray backslash-named file suspected to come from raw
  `NtCreateFile` dispatch remain follow-up work.

### Follow-up: check the syscall leak before changing the scheduler

- The saved strace confirms repeated Linux `creat("\\", ...)` calls returning file descriptors (and `creat(".", ...)`
  returning `EISDIR`). Beer’s SIGSYS handler already dispatches service `0x55` as `NtCreateFile` when it intercepts a
  guest call; the old trace lacks the instruction pointer, so it does not yet show which caller escaped dispatch.
  This is a separate confirmed symptom, not yet an explanation for the scheduler deadlock.
- A 23 s run with `strace -f -i -e trace=creat` reproduced the leak on multiple threads with post-syscall RIP
  `0xfef61ab4`, inside synthetic ntdll (base `0xfef50000`). Other guest syscalls in the same run were intercepted.
  This narrows the issue to a path where interception is inactive, not a missing `NtCreateFile` service number.
  Evidence: `/tmp/beer-fh6-creat-ip.log` and `/tmp/beer-fh6-creat-run.log`. Next test: existing short ntdll export stubs,
  which dispatch through the compatibility entrypoint without issuing a host syscall at that address.
- **A/B result:** `BEER_SHORT_NT_STUBS=1` eliminated every traced `creat` call in a 35 s run. FH6 still reached BD12
  device/queues and timed out without `CreateSwapChain`. This is a workaround for the observed file leak, not a startup
  fix or a reason to change default stubs for other titles. Logs: `/tmp/beer-fh6-short-creat-{run,ip}.log`.
- **Lane 6 can reach the pump check:** The return RVA `0x3029735` in X's stack is a direct call to the scheduler’s
  `0x1430a5510` polling wait, not a blocking kernel event call. The `0x2300000` gate compares the allocator's
  `+0x00` minus `+0x10`, plus the reclaim helper’s returned byte count if needed. That is not host RSS or free RAM.
  A second gate checks two counters, and the pump only selects tasks with descriptor `[*0x14a936c58]`; making it run
  would not automatically drain Q1. Need a live counter snapshot and a descriptor match before testing a workaround.
- First short-stub allocator probe exited after 7.9 s with the same unhandled `0xc0000005` at `0x1459dd805` seen in
  prior baselines; no scheduler snapshot was taken. The short-stub workaround does not eliminate the early-crash variant.
- The retry reproduced the lane 6/5/render wait cycle under short stubs with two Q1 tasks. At ~20 s the allocator
  fields `+0x00/+0x10` were `0xd200000/0x40f009`, giving `0xcdf0ff7`, above the pump's `0x2300000` threshold.
  Low allocator headroom does not explain why the pump did not clear Q1 in this sample. Isolate the second gate or
  descriptor filter next. Log: `/tmp/beer-fh6-alloc-short-2.log`.
- **Pump hypothesis narrowed:** Both queued tasks have vtable RVA `0x6972930`; its `+0x100` accessor (`0x143099860`)
  returns `[*0x14a936e38]`. The pump selects `[*0x14a936c58]`, a different descriptor initialized separately.
  Relaxing the allocator gate alone would not select T. Trace the normal route into Q1 instead.
- **Q1 is an intentional route:** `0x1430a2710` enqueues directly at scheduler `+0x90` and wakes the associated
  worker; `0x1430a2420` also routes eligible priority submissions there. `0x143094530` removes and reinserts on
  the *same* queue, not a lane-to-Q1 migration. Which submission path queued T in the recorded run is still unverified.
- **CPU placement experiment:** Disabling Beer’s P-core steering (`BEER_PCORE_MAIN/PRIORITY/RENDER=0`, short stubs
  still enabled) reached graphics and compute pipelines but timed out at 39 s without swapchain. Lane 6 was idle,
  Q1 had no reported backlog, and render was in the previously observed alternate wait at RVA `0x16bbee6`.
  Its raw stack contains a pending class-8 task (`+0x34/+0x35 = 00/04`); verify that it is the actual wait target
  and find its queue/consumer next. One run does not show steering caused the first cycle. Log: `/tmp/beer-fh6-nosteer.log`.
- **Alternate wait confirmed:** The future's `+0x08` field and the saved wait-wrapper argument both point to the
  pending class-8 object (vtable RVA `0x662ed20`). Lanes 7/8 were in their normal waits and Q2 did not report a
  backlog. The dump only printed the first 64 of 144 lane-0 entries, so absence from that dump does not prove
  the object is unqueued. The object's class does not by itself identify its queue.
- **Lane 8 wait detail:** At RVA `0x30a5cfa` the guest actually calls `WaitForMultipleObjects(3, ..., TRUE, 1000)`;
  the generic `[STACKS]` line carries a stale single-wait timeout, not an infinite wait here. The worker polls its
  dedicated queue at `sched+0x5b0` after a timeout and calls the Q2 worker path on success. Beer’s wait-all uses
  separate readiness and consumption passes, which can race other consumers, but no such race was observed in this
  run. Use `BEER_WAIT_DIAGNOSTICS=1` to validate returns before changing synchronization semantics.
- The first wait-traced soak hit the known early AV at 8.6 s. Before exit, lane 8 returned both success (776 ms)
  and `WAIT_TIMEOUT` (1000 ms, twice) at `0x1430a5cfa`, confirming the call does not wait indefinitely in Beer.
  Log: `/tmp/beer-fh6-waitall.log`.
- Updated the opt-in `BEER_DUMP_SCHED_Q` diagnostic to scan up to 4096 entries per queue, print pending/running entries
  beyond the first 64, and report omitted or incomplete entries. No default scheduling behavior was changed.
  `make -j4` passed; existing unrelated compiler warnings remain. Build log: `/tmp/beer-fh6-qscan-build.log`.
- First run of the rebuilt diagnostic exited on the known AV at 9.6 s, before the scheduled snapshot. Lane 8 again
  returned ordinary ~1 s timeouts. Log: `/tmp/beer-fh6-qscan.log`.

### 2026-12-01/02 PBZ ray tracing: GPU hang fixed (shader identifiers across pipelines)
- Root cause of the DispatchRays hang (InjectShadowedDirectionalLightRGS): PBZ builds each raygen shader into its own small
  state object, writes the shader table with that object's identifier and dispatches with the full pipeline. D3D12 keeps a
  shader's identifier equal across state objects; Vulkan group handles differ per pipeline, so the GPU jumped to a foreign
  handle. Found with BEER_DXR_RAYGEN_CHECK=1 (record vs bound pipeline; names the owner pipeline). Ruled out on the way:
  traversal (BEER_DXR_CULL0 still hung), the 3D image write (BEER_DXR_NOWRITE still hung), CB heap indices (BEER_DXR_CB_LOG:
  correct TLAS + 3D UAV slots), BLAS refits (BEER_BD12_AS_FREEZE).
- Fix (bd12_rtpipe.c): every live pipeline's group handles map to export names; at DispatchRays each CPU-readable table region
  with a foreign handle is copied to command-allocator scratch (64-byte aligned) with the bound pipeline's handle of the same
  export. BEER_DXR_SBT_TRANSLATE=0 disables. Tables only the GPU can read are not translated (none seen in PBZ so far).
- Result: RT on at the title screen, 18000+ dispatches over 3 min with AddToStateObject-grown pipelines, no hang or device loss.
  Gameplay visuals not yet checked by the user.

### RDR2 (FitGirl v1311), 2026-12-15: random load failures traced to two Beer bugs
- **Vulkan driver ran with guest system calls blocked.** Guest code calls the Vulkan thunks directly (no import
  trampoline), so every NVIDIA driver system call went through the SIGSYS handler (~1M in 2 min), and the calls that
  cannot run there (clone3 for driver threads, rt_sigreturn) were re-run natively with the selector left off. The game
  then ran with its raw SYSCALLs executing as Linux system calls: futex errors, stack smashing, `bad_alloc` in
  libnvidia-gpucomp, an Xid 31 MMU fault. `beer_vk_common` now unblocks guest calls for the driver call and blocks them
  again on return (per-thread return-address stack). `BEER_VK_KEEP_SELECTOR=1` restores the old behaviour.
- **GetAdaptersAddresses returned NULL DnsSuffix/Description/FriendlyName.** RDR2's protection measures them with an
  inline wcslen (img+0x7165e04). The access violation reached EMP.dll's vectored handler, which treats every AV as its
  own NULL-call trick (resume at `add rsp,0x198; ret`): the thread climbed its stack 0x1a0 at a time into garbage, and
  the game died with ERROR:FFFFFFFF (its allocator freeing 0xb30f6af7, line 0x361) or a SIGILL on 0xff bytes. Windows
  never returns NULL there; Beer now returns L"", "Ethernet Adapter"/"Wireless Network Adapter" and "Ethernet"/"Wi-Fi".
- Result: the first run after the fix reached the settings menu at 60 fps with no faults. Needs several more runs and a
  story-mode check.
- Diagnostics: `BEER_VEH_LOG=1` (every vectored dispatch, registers of guest AVs, NULL-call frames),
  `BEER_MSGBOX_DUMP_IMAGE=<dir>`, `BEER_FAULT_NODEFER=1`, `BEER_VKERR_ALL=1` (noisy: void commands log garbage),
  `[UNHANDLED]` lines now show the faulting code bytes, `BEER_SYSCALL_HOST_STATS` logs host calls re-run natively.
