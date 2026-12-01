# MISTRAL-AI-PROJECT-1
Just wanted to create a manual scheduler for games.

---

# Thermal Governor

A single injectable Windows DLL (`governor.dll`) plus a launch-time injector that gives
closed-binary PC games external pacing, CPU, and memory controls — the practical,
process-level analogue of the deliberate work placement PS3 developers did with SPURS:
you decide how much CPU the game may use, which cores it may use, when frames are
allowed to surface, and how much memory it may commit. Works with D3D9, D3D10, D3D11,
D3D12 (DXGI swapchains), OpenGL/WGL, ANGLE (EGL), and Vulkan.

Everything here is external. The governor never modifies game code, never patches
instructions, and never touches a game's internal allocator or scheduler — see
[Honest limitations](#honest-limitations).

## For players (no coding needed)

1. **Download** the latest thermal-governor-win64.zip from the Releases page and
   extract all files to a folder (e.g. right-click → **Extract All**). Files must be
   on disk — running from inside the zip view does not work.
2. **Double-click `governor_setup.exe`** in that folder.
3. **Pick your game** in the file browser, answer four simple questions
   (frame limit, max CPU %, reserved cores, pacing precision), and the game starts
   with the governor active.
4. Done. The settings are saved to `thermal_governor.ini` in the same folder —
   running the helper again updates them.

Notes for players:

- **Warning — anti-cheat:** use on single-player games or your own builds. Help or
  online anti-cheat (EAC/BattlEye-style) can treat the injected DLL as a cheat and
  ban the account.
- Everything the helper did is written to `governor.log` in the same folder.
- The first time you run `governor_setup.exe`, Windows may show
  "Windows protected your PC" because the build is not code-signed. Click
  **More info** → **Run anyway**. The alternative is paying for a code-signing
  certificate; the executable's source is in `tools/governor_setup.cpp`.
- The build methods below are only needed if you want to compile it yourself;
  the release zip contains ready-built files.

## What it does

Want to understand the machinery without running anything? Read
[docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md) — every step of the runtime loop with
the raw code that executes at that step, or [docs/RUNTIME-EVENTS.md](docs/RUNTIME-EVENTS.md)
— the same story in plain language.

| Control | Mechanism | Config |
| --- | --- | --- |
| FPS cap (frame pacing) | Pre-present sleep in hooked present calls, per API | `framerate.*`, `pacing.spin_guard_ms` |
| Whole-process CPU hard cap | Job Object `JOB_OBJECT_CPU_RATE_CONTROL` (Windows 8+) | `cpu.cpu_rate_permille` |
| Core placement | `SetThreadAffinityMask` on every thread, re-swept for new threads; or "reserve N low cores" PS3-style - topology-aware: efficiency cores are reserved first on hybrid CPUs (E-cores on Intel), falling back to lowest indices elsewhere | `cpu.affinity_mask`, `cpu.reserve_cores` |
| Thread priority | `SetPriorityClass` for the whole process | `cpu.priority_class` |
| Memory commit cap (experimental) | Job Object `JOB_OBJECT_LIMIT_PROCESS_MEMORY` - a hard ceiling that can cause allocation failures inside the game; off by default, not a memory optimizer | `memory.commit_limit_mb` |
| Power plan | `PowerSetActiveScheme` at start (optional) | `power.plan` |
| Forced vsync / swap interval | Overrides `SyncInterval` on D3D10/11/12 presents | `present.dxgi_force_sync_interval` |

The frame pacer is pre-present (the RTSS approach): it sleeps *before* calling the
game's real present, holding a clean cadence. A late frame resets the cadence instead
of scheduling a catch-up burst. A precision spin window (default 2 ms) covers the tail
of each wait that Windows' `Sleep(1)` grain cannot. `timeBeginPeriod(1)` is set while
loaded.

## Build

Needs CMake 3.20+ and one of:

- Visual Studio 2022 (or Build Tools): `cmake -B build -A x64 && cmake --build build --config Release`
- MinGW-w64: `cmake -B build -G "MinGW Makefiles" && cmake --build build`, add
  `-static -static-libgcc -static-libstdc++` to the link flags if you want a
  dependency-free DLL.

Outputs:

- `governor.dll` — the governor itself
- `governor_injector.exe` — launch/attach injector

## Usage

### 1. Configure

Put `config/thermal_governor.ini` next to `governor.dll`, named `thermal_governor.ini`
(the DLL loads the file from its own directory and logs to `governor.log` in the same
place). Defaults are conservative: caps off, `enabled = false` means the DLL stays idle
after injection.

### 2. Launch

```
governor_injector.exe --launch "C:\Games\SomeGame\SomeGame.exe" --args "-fullscreen" "C:\Tools\thermal-governor\governor.dll"
governor_injector.exe --pid 12345 "C:\Tools\thermal-governor\governor.dll"
governor_injector.exe --pid SomeGame.exe "C:\Tools\thermal-governor\governor.dll"
```

`--launch` starts the process suspended, injects, then resumes — this is the reliable
path because every graphics API is captured from process start. `--pid` attaches to a
running process (id or executable name): CPU scheduling (affinity, caps, priority)
applies immediately, and OpenGL/EGL or statically-imported Vulkan titles are paced
from attach too. D3D9/D3D10/D3D11/D3D12 frame pacing, however, only hooks swapchains
created after the attach — those games get their frame limit once they next create a
swapchain (an alt-tab or resolution change usually triggers it). No crash either way;
coverage just starts later.

### 3. Reload

Edits to the INI are picked up by calling the DLL's exported `GovernorReload` (or by
re-injecting; the worker also re-runs scheduler sweeps continuously).

## Hooking design (why it is the safe subset)

Only two hooking primitives are used, both documented COM/PE facts, no byte patching:

1. **IAT hooks** — the DLL walks every loaded module's import tables and replaces
   entries such as `d3d9.dll!Direct3DCreate9`, `dxgi.dll!CreateDXGIFactory{,1,2}`,
   `opengl32.dll!wglSwapBuffers`, `vulkan-1.dll!vkQueuePresentKHR`. The game still
   calls the real functions; the governor just observes what they return.
2. **COM vtable hooks** — objects gained that way (device, swapchain, factory) get
   their `Present` slots replaced. Slot indices are fixed by the ABI, so they are
   constants, not guesses — [verified below](#vtable-index-verification).

Effects: capturing swapchains at creation time, pacing presents, overriding the
swap interval. `VirtualProtect` is applied only to the exact 8-byte slot being written.

## Vtable index verification

These indices were cross-checked against independent sources (Wine's IDL files,
ReShade's DXGI implementation, OBS Studio's graphics-hook plugin), not from memory:

| Interface | Method | Index | Source |
| --- | --- | --- | --- |
| `IDXGISwapChain` | `Present` | 8 | Wine `dxgi.idl`; ReShade `dxgi.cpp` |
| `IDXGISwapChain1` | `Present1` | 22 | ReShade `dxgi.cpp` |
| `IDXGIFactory` | `CreateSwapChain` | 10 | Wine `dxgi.idl` |
| `IDXGIFactory2` | `CreateSwapChainForHwnd` | 15 | ReShade |
| `IDXGIFactory2` | `CreateSwapChainForCoreWindow` | 16 | Wine IDL method order |
| `IDXGIFactory2` | `CreateSwapChainForComposition` | 24 | ReShade |
| `IDirect3D9` | `CreateDevice` | 16 | Wine `d3d9.idl` ordering |
| `IDirect3D9Ex` | `CreateDeviceEx` | 17 | Wine `d3d9.idl` ordering |
| `IDirect3DDevice9` | `Present` | 17 | Wine IDL; widely used in capture tools |
| `IDirect3DDevice9Ex` | `PresentEx` | 121 | OBS Studio `d3d9-capture.cpp` |
| `IDirect3DSwapChain9` | `Present` | 3 | OBS Studio (not used here, noted for reference) |

## Vulkan notes

Two modes:

- **IAT mode (default)** — works for titles that statically import
  `vkQueuePresentKHR` (or `vkQueueSubmit`; choose with `vulkan.pace_point`).
  Most native Win32 Vulkan games do.
- **Layer mode (`vulkan.layer = true`)** — the DLL also exports the four
  layer entry points (`vkEnumerateInstance{Layer,Extension}Properties`,
  `vk{Instance,Device}GetProcAddr`) under the name `VK_LAYER_THERMAL_GOVERNOR`, and
  participates in loader chaining via `VK_LAYER_LINK_INFO`. For titles that resolve
  all entry points dynamically, register it:

  1. Create `governor.json` next to the DLL:
     ```json
     {
       "file_format_version": "1.0.0",
       "layer": {
         "name": "VK_LAYER_THERMAL_GOVERNOR",
         "type": "GLOBAL",
         "library_path": ".\\governor.dll",
         "api_version": "1.1.0",
         "description": "Thermal governor: frame pacing and CPU placement"
       }
     }
     ```
  2. `set VK_LAYER_PATH=C:\Tools\thermal-governor`
  3. Enable it: `set VK_INSTANCE_LAYERS=VK_LAYER_THERMAL_GOVERNOR`

  This layer path is secondary: if the game never loads the layer, the IAT hooks
  still apply, and if the layer loads, the guard rejects any self-recursive proc
  address so the hooks cannot stack on themselves.

## Honest limitations

Read this before judging the design:

- **This cannot replace a game's internal allocator or scheduler.** A closed binary's
  internal memory layout, thread pool, and job graph are its own. What an external
  DLL can do is exactly what is implemented here: cap the process's total CPU, steer
  which logical cores its threads run on, deprioritize it, cap its commit, pace its
  frame surfacing, and force the swap interval. That set of levers is what actually
  reduces heat/throttling on Windows; the PS3 analogy is directional, not literal —
  the PS3 reserved cores at build time, which is only possible when you own the source.
- **CPU-rate caps require Windows 8+** and fail on some hosts when the game is already
  inside an incompatible job (some launchers create one). The log will say so and the
  rest of the controls still apply.
- **Dynamically-loaded Vulkan functions** are invisible to IAT hooks; that is what
  layer mode addresses above.
- **A CPU-rate cap is a hard ceiling, not smart scheduling.** When the game hits the
  cap, its threads pause until the next scheduling interval - frame times can get
  uneven. If you see stutter with a cap set, lower the cap's severity or reserve
  cores instead and measure. Restricting CPU reduces heat but can cost performance;
  they are competing objectives.
- **Nothing system-wide lingers.** On shutdown or disable the governor restores the
  original priority class, power plan, and thread affinity, and clears the job caps.
  Exception: if the game process is killed (Task Manager, crash), Windows skips
  exit callbacks and a changed power plan stays until you switch it back.
- **Injection can trigger anti-cheat.** EAC/BattlEye-style anti-cheat treats DLL
  injection as hostile and can ban the account. Use this on single-player games or
  your own builds only. This is inherent to injection, not specific to this tool.
- Mature prior art doing overlapping work: Special K (present hooks, pacing), RTSS
  (pre-present pacing). The scheduler side (job object CPU rate + affinity sweeps) is
  the part those tools do not do.

## Verification done on this tree

- In-memory PE64/PE32 import-table parsing is covered by a portable test suite
  (`tests/test_portable.cpp`, builds on any platform): dual-site matching across two
  descriptors, case-insensitive module matching, original-pointer capture,
  idempotency, malformed-input rejection, INI parsing, and pacer cadence math —
  all green (`cmake --build build && ctest`).
- All Windows translation units type-check cleanly under `-Wall` (MSVC and
  MinGW-w64 compatible: no MSVC-only extensions required, all function-pointer
  transitions through `reinterpret_cast`).
- Runtime verification must happen on Windows — compile, launch a test via the
  injector with an FPS cap, and confirm `governor.log` shows the hooks installed and
  the pacer engaging. `enabled = false` leaves the process untouched.

## Layout

The project is modular. Each directory is one entity in the architecture model
([docs/ARCHITECTURE-EER.md](docs/ARCHITECTURE-EER.md)), built as its own CMake
target, and dependencies only flow downward: `runtime → scheduler, hooks → {core, pe}`
and nothing else.

```
src/core/             CONFIG + PACER + PE_PARSER declarations
  tgov_types.h          config struct, pacer, parse helpers, PE API
  config.cpp            INI reader
  pacer.cpp             frame pacing math
src/pe/               PE_PARSER (depends on nothing)
  pe.cpp                import-table walker + IAT overwrite (own byte-level parser)
src/hooks/            CAPTURE + PRESENT_GATEWAY + HOOK_PLUMBING
  tgov_win.h            Windows glue declarations
  iat.cpp               logging, self-module discovery, IAT/COM vtable hooks across all modules
  hooks_dx9.cpp         D3D9/D3D9Ex capture + Present/PresentEx
  hooks_dxgi.cpp        D3D10/11/12 via DXGI capture-path + Present/Present1
  hooks_opengl.cpp      WGL + ANGLE/EGL swap pacing
  hooks_vulkan.cpp      IAT pacing + optional real Vulkan layer
src/scheduler/        SCHEDULER
  scheduler.cpp         job object, affinity sweeps, priority, power plan
src/runtime/          GOVERNOR_DLL lifecycle
  governor.cpp          lifecycle, config reload, worker thread
tools/injector.cpp    INJECTOR: suspended-launch / attach
tools/governor_setup.cpp  CONTROL_SURFACE (player wizard: file dialog + INI + launch)
docs/                 ARCHITECTURE-EER.md — the entity model every change must fit
                      RUNTIME-EVENTS.md — plain-language start-to-finish event list
config/               sample INI, fully documented
tests/                portable test suite
```
