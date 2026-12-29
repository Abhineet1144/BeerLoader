# Compare a real Steam launch in Beer

`BEER_STEAM_INHERIT_LAUNCH_ENV=1` disables Beer's startup backfill of
`SteamAppId` and `SteamGameId`. The Manager's **Preserve inherited Steam
launch environment** switch also skips its per-game ID defaults. Present
values (including empty ones) are kept. Other Steam variables already pass
through normal environment handling. The option does not start Steam,
choose a different Steam API backend, modify ownership checks, create an
overlay, or claim a Steam parent. With no Steam launcher it simply leaves
missing IDs missing.

## Run the genuine Linux Steam shortcut variant

1. In the signed-in Linux Steam client, create a **separate non-Steam
   shortcut**. Set Target to the absolute path to Beer's native Linux loader
   and Start In to the existing game executable's directory. Keep forced
   Proton compatibility off: the Target is a Linux executable.
2. Set launch options as below, substituting the real game EXE path. Use the
   same Beer prefix, renderer, and legitimate Steam and GDK settings as the
   direct reference launch. Supply additional Beer settings before
   `%command%`, not by assigning any `Steam*` identity fields. Do not change
   the original shortcut or the game files.

   ```sh
   env BEER_STEAM_INHERIT_LAUNCH_ENV=1 BEER_STEAM_LAUNCH_TRACE=1 %command% --renderer=vulkan --presenter=auto --audio=fmod --prefix="$HOME/.beer/prefixes/default" "/absolute/path/to/game.exe"
   ```

3. Start it from Steam and record whether the shortcut or another library
   entry is shown as Playing and whether the guest self-exits. These are
   separate observations. Beer's trace reports presence, lengths, and source
   flags for fixed environment names, not their values. Capture the full
   launch log privately if collecting it.

Linux Steam starts Beer in this configuration, not a native Windows EXE.
Its parent chain, overlay, and private client behavior may differ from
Windows. This tests authentic inherited context; it does not promise
Windows-equivalent process attribution or a shutdown fix.

## What is known from Windows

The existing FH6 comparison shows the same EXE and EXE-only command line;
Explorer was the direct-launch parent and Steam the shortcut-launch parent.
The saved shortcut used the EXE directory as Start In and no extra options.
The shortcut action's logged ID matches its saved non-Steam shortcut. But
while the action was in `CreatingProcess`, the client added PID 10256 under
[official FH6 AppID 2483190](https://store.steampowered.com/app/2483190/),
before logging `WaitingGameWindow`. Six seconds later it explicitly removed
PID 10256 from the official running list and added the same PID under AppID
480. The logged overlay-start marker came another six seconds later. Direct
PID 432 was tracked under 480 without that initial official association.
This identifies the client event consistent with the reported tile lighting
up, but not the instruction or rule that selected the official ID. The
direct and shortcut processes lasted about 223 s and 748 s respectively;
the logs do not identify who initiated the exits.

The Dec 27 genuine Linux Steam/Proton shortcut likewise logged an action
matching the saved non-Steam shortcut and an official-AppID process add
between `CreatingProcess` and `WaitingGameWindow`. Its tracked launch PID
exited with code 0 about nine seconds later, with no gameplay confirmed.
The Linux UI was not captured. Official process attribution, by itself,
does not explain the Windows run's longer lifetime. Compare the first
seconds of launch through the Windows reassignment, including environment,
module-load timing and visible tile changes, instead of treating the initial
app ID as a launch setting to reproduce.

To compare environments, capture process-start details using
[Process Monitor](https://learn.microsoft.com/en-us/sysinternals/downloads/procmon)
on Windows for one direct launch and one genuine Steam shortcut launch.
Match the EXE path, hash and process ID. Compare parent image, working
directory, command line and the presence/equality of allowlisted launch
variables (`SteamAppId`, `SteamGameId`, `SteamOverlayGameId`,
`SteamClientLaunch`, `SteamClientLaunchType`). Inspect captured data locally;
share only redacted presence and equality results. Keep account names, IDs,
tokens and raw environment blocks out of shared logs. If the selected trace
does not expose the environment, mark those fields unknown. Separately use
the [Windows wait-capture procedure](fh6-windows-wait-capture.md) to compare
the actual timed wait and teardown.