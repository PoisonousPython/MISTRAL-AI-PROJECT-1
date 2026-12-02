# Runtime events, start to finish

This is the complete list of everything the governor does, in order. Read [HOW-IT-WORKS.md](HOW-IT-WORKS.md) if you want code snippets with each
step; this page is the plain-language version, one list per phase. For the
formal entity model behind it, see [ARCHITECTURE-EER.md](ARCHITECTURE-EER.md).

## What exists while the governor runs

A handful of small pieces of memory, created once:

- **Config** — the settings loaded from `thermal_governor.ini`. Written only by
  the parser; everything else reads it.
- **4 pacers** — one per graphics API (D3D9, DXGI, Vulkan, OpenGL). Each holds a
  frame interval and remembers when the last frame was presented.
- **Scheduler state** — a Job Object handle, the affinity mask in use, and a
  saved copy of whatever the governor changed (priority, power plan, affinity).
- **Runtime state** — one worker thread, one "stop" event, one module counter.
- **Log** — one append-only file, `governor.log`.
- **Hook records** — for every hooked function, the address of the real one.

## Phase 0 — before the game exists (the setup wizard)

1. You run `governor_setup.exe` from the extracted folder.
2. It checks `governor.dll` and `governor_injector.exe` are beside it. If not:
   friendly extraction hint, nothing else happens.
3. You pick the game (file dialog, or typing the path).
4. You answer 4 questions: frame limit, max CPU %, reserved cores, pacing
   precision. Pressing Enter accepts the default. Impossible answers
   (`inf`, `nan`, negatives, absurd numbers) are rejected or clamped.
5. Settings are written to `thermal_governor.ini` next to the DLL.
6. The wizard starts the injector for you (launch or attach).

## Phase 1 — the injector (a few milliseconds, outside the game)

1. Starts the game **suspended** (launch mode): it exists but has not run one
   instruction of game code yet. Or attaches to a running game (attach mode).
2. Refuses 32-bit targets with a readable message (this build is 64-bit only).
3. Writes the DLL's path into the game's memory and starts a thread that loads
   it. If any step fails, the suspended game is terminated — a half-set-up game
   is never left behind.
4. Once the DLL is loaded, the injector starts the governor's runtime by calling
   its one exported entry point, `GovernorReload`, through a second remote
   thread. This ordering keeps Windows' loader lock out of the way.
5. Launch mode: the game's main thread is still suspended at this point, so the
   governor is fully configured **before the game's first frame**.

## Phase 2 — DLL attach (microseconds, inside the game)

`DllMain` does exactly two things and returns: remembers its own module handle,
and disables per-thread attach notifications. No threads, no waiting, no work —
this is deliberate, because doing work inside `DllMain` can deadlock.

## Phase 3 — runtime start

1. Opens `governor.log`, logs the game's exe path.
2. Creates the stop event (this doubles as the "already started" flag).
3. Switches the Windows timer to 1 ms resolution — this is what makes the
   pacer's short sleeps accurate.
4. Counts loaded modules (used later to notice late-loaded graphics DLLs).
5. Runs `ReloadNow` (the next phase), then creates the single worker thread.

## Phase 4 — ReloadNow: the single gate

Everything flows through this one function, at start, on reload, and on
disable:

1. Parse the INI. Missing file → logging says so and the governor idles
   (fail-safe). Every number is clamped; nonsense values fall back to defaults.
2. Give all 4 pacers their frame interval (per-API limit if set, else the
   global one; 0 = uncapped) and their spin-guard.
3. If `enabled`: install all hooks (harmless if already installed) and start
   the scheduler.
4. If not `enabled`: shut the scheduler down (full undo — priority, power plan,
   affinity, caps).

## Phase 5 — hook installation (per graphics API)

Two mechanisms only, both reversible by construction, both idempotent:

- **IAT slots**: for every loaded module, find the entries that point at
  `CreateDXGIFactory*`, `D3D11/D3D10CreateDeviceAndSwapChain`,
  `Direct3DCreate9*`, `wglSwapBuffers`, `vkQueuePresentKHR` (or
  `vkQueueSubmit`), and swap the pointer to the governor's version.
- **COM vtable slots**: when the game creates a factory/swapchain/device
  through those entry points, swap that object's `CreateSwapChain*`,
  `Present`/`Present1`/`PresentEx` vtable entries the same way.

One 8-byte slot is unlocked, written, and re-locked each time. The original
pointer is kept. Hooking the same slot twice changes nothing.

## Phase 6 — scheduler start

1. Save everything it is about to change: process priority, process affinity,
   active power plan.
2. Compute the game's allowed CPU set: an explicit mask from the INI, or
   "reserve N low-performance cores" chosen topology-aware (efficiency cores
   first on hybrid CPUs, lowest indices as fallback).
3. Apply: priority class, power plan, Job Object with the CPU-rate cap and/or
   commit limit.
4. Sweep all existing game threads onto the allowed set once.

## Phase 7 — the hot path (every frame, all session long)

When the game presents a frame:

1. The detour runs first (one extra indirect call — this is the entire
   overhead when uncapped).
2. The pacer decides: uncapped → return instantly. Ahead of schedule → claim
   the next time slot and sleep until it (the sleep happens **outside** the
   mutex, so game threads never queue behind a sleeping one). Behind → skip,
   no catch-up burst.
3. Sleeping is coarse `Sleep(1)` until the last ~2 ms, then a short yield-spin,
   bounded by your spin-guard setting.
4. DXGI only: the vsync request can be overridden from the INI.
5. The real present runs, untouched, and its result is returned.

## Phase 8 — the worker loop (every 250 ms)

One thread, sleeping most of its life:

1. Registers itself as a governor thread (sweeps never pin the worker to the
   game's restricted cores).
2. Every sweep interval: re-apply the affinity mask — this re-clamps new
   threads the game spawned (loaders, streaming workers, shader compilers).
2. Check the loaded-module count. Changed → re-run the hook installs, so a
   graphics DLL loaded after startup is still caught.
3. The stop event wakes it early — that is the shutdown signal.

## Phase 9 — reload and disable (mid-session, no restart)

Calling `GovernorReload` again re-runs Phase 4: fresh INI values, rates
re-applied, hooks re-checked, scheduler started or fully undone. Disabling
puts back the saved priority, power plan, and thread affinity, and clears both
Job caps before releasing the job.

## Phase 10 — shutdown (fixed order)

On process exit: timer resolution restored, worker stopped and joined, saved
priority/power plan/affinity put back, Job caps cleared while the handle still
exists, job released, log closed.

One honest exception: if the game process is **killed** (Task Manager,
TerminateProcess), Windows skips all exit callbacks, so a changed power plan
stays until you switch it back. Nothing else lingers: affinity and priority
die with the process, and the Job Object's caps do too.

## Failure behaviour (each one logs and degrades, never crashes the game)

| Event | Result |
| --- | --- |
| Config file missing/unreadable | governor idles, logged |
| Event/thread creation fails | logged, governor inert |
| Injection step fails (launch mode) | suspended game terminated, exit code 1 |
| 32-bit target | refused with readable message, exit code 3 |
| Runtime start fails | injector says so in plain words, game still runs ungoverned |
| Unknown priority/plan name in INI | logged, that one setting skipped |
| Job assignment refused | logged, no caps, everything else works |
| Swapchain/device created before attach | CPU scheduling applies now; frame
pacing starts at the next swapchain/device creation (alt-tab, resolution change) |

## What never happens

- No byte patching, no detours, no instruction-level work.
- No allocations, no sleeps, no logging in the per-frame path (log lines happen
  only on install/reload/sweep events, not per frame).
- No hooking of the governor's own modules.
- No vtable restores on shutdown (the DLL dies with the process anyway).
- No state kept "for later" — every field in memory has a live consumer.

## Cost summary

- Uncapped frame: one indirect call + a mutex pair + two clock reads.
- Capped frame: additionally one 1 ms sleep when ahead of schedule.
- Every 250 ms: one thread snapshot + one affinity call per game thread.
- Every 1000 ms: one module count check.
- Per reload: one INI parse + one idempotent hook pass.
- Whole session: one worker thread, one event, one log file, four pacers.
