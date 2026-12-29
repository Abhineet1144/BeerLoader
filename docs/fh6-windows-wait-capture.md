# FH6: Windows comparison for the timed exit

**Question:** Does the same startup worker finish its long wait with
`STATUS_TIMEOUT` on Windows, and if so, does it take the same follow-up path?
The earlier Windows recordings establish that the Steam shortcut reached
driving, but do not contain syscall return statuses. The similarly named
`windows-match` trace is a Beer run with a matching runtime, not a Windows trace.

## Capture on Windows

Use the existing Steam shortcut that previously reached gameplay. Keep the
installation, signed-in accounts, launch route and settings unchanged. Start
recording before launching from Steam. Do not attach a debugger or inject code.

1. Install Windows Performance Toolkit (Xperf and Windows Performance Analyzer)
   from the Windows ADK if needed. Open an elevated PowerShell in a new local
   directory with several GB free. Check `xperf -providers KF` for `SYSCALL`.
   Do not stop or replace an existing kernel recording if the start fails.
2. First do a brief smoke capture with these settings. Check that syscall entry
   and exit events are present and that entry stacks resolve to user-mode image
   frames. Measure file growth and confirm there is enough room for the real run.
   Use a fresh directory for the real run so it cannot replace the smoke trace.

   ```powershell
   xperf -on PROC_THREAD+LOADER+SYSCALL -stackwalk SyscallEnter -buffersize 256 -minbuffers 64 -maxbuffers 256 -filemode Circular -maxfile 4096 -f fh6-kernel.etl
   ```

3. In the real run, note the UTC launch time. When the car is controllable,
   note the time and keep playing. Aim for at least 240 seconds from launch and
   60 seconds of driving, unless the game exits sooner. Note the time and
   whether it exited on its own or was still running when recording stopped.
   Stop only the recording you started, then inspect its statistics:

   ```powershell
   xperf -d fh6-waits.etl
   xperf -i fh6-waits.etl -a tracestats -timespan actual -detail
   ```

4. Check for lost events and that the circular trace actually retained the
   launch and first waits. If the start was overwritten or key events/stacks
   are missing, the trace cannot establish a negative result. Syscall tracing
   and stack walking can affect timing; note if this run no longer reaches
   driving as the untraced run did.

This is system-wide kernel metadata, not a packet capture, but the raw trace
can still contain unrelated process and image paths. Keep it private. Share
only FH6 elapsed timestamps, build/hash match, module-relative frame offsets,
thread relationships, syscall names, statuses and gameplay milestones. Do not
share credentials, request/response bodies, raw absolute paths or the full ETL
unless separately reviewed for disclosure.

## Compare the worker, not its thread ID

In WPA or an ETW reader, identify the game process from its process start and
image events. Resolve kernel syscall addresses with Microsoft symbols as needed.
Pair each wait entry with its corresponding exit on the same Windows thread;
if entry/exit attribution or the user-mode stack is unavailable, mark the
result inconclusive. Match the worker by game-module-relative stack frames,
early startup timing, sibling pattern and post-wait calls, not Beer's guest TID
or elapsed duration alone. The Beer stack scan gives *candidate* return
addresses, not a verified unwind.

| Signal | Beer reference: timeout-helper run |
| --- | --- |
| Candidate wait frames | `image+0x5498842`, `image+0x536a069` |
| Long wait | Starts at 4.305 s, returns `0x00000102` at 140.902 s |
| Follow-up | Performance-counter query, separate roughly 250 ms wait returning `0x00000102`, then event set and thread creation |
| Helper and shutdown | Helper at `image+0x546dbe0` starts at 141.153 s; worker requests self-termination at 141.912 s |

- **Matching wait returns `0x00000000` during a driving run:** investigate
  the startup signal path. Syscall entry/exit events do not record wait
  arguments, so a nearby `NtSetEvent` alone does not identify the same object.
- **Matching wait returns `0x00000102`, but no matching shutdown sequence:**
  concentrate on the first differing result or branch after the wait. A
  missing helper is only meaningful if thread events cover that interval.
- **Matching timeout and helper also occur while driving:** investigate the
  earlier loading difference independently; neither observation by itself
  explains why Beer does not reach driving.
- **No matched worker, missing status, or no driving in the traced run:**
  inconclusive. Do not infer that Windows signals the event or that the trace
  reproduced the successful baseline.

References: Microsoft [Xperf start options](https://learn.microsoft.com/en-us/windows-hardware/test/wpt/start),
[stack walking](https://learn.microsoft.com/en-us/windows-hardware/test/wpt/stackwalk),
[syscall entry](https://learn.microsoft.com/en-us/windows/win32/etw/syscallenter)
and [syscall exit](https://learn.microsoft.com/en-us/windows/win32/etw/syscallexit).