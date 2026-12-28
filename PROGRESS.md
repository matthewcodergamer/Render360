# Render360 progress report

Branch: `claude/xbox-360-emulator-optimization-74g72w`. Test title: Banjo-Tooie (XBLA).

## Verified
- Banjo-Tooie boots and renders its loading screen ("Loading…") through the
  HIR executor and guest JIT. File loading finishes (`db360.textures.cmp`,
  ~50 MB, is read in full); 7 title threads run.
- CPU: guest JIT compiles Xenia HIR to WebAssembly. Headless speed is about
  665M guest instructions/s over Banjo's first 30B instructions (see Step 1).
- Deterministic headless runs (`run-title --deterministic 1000`): two
  identical runs match through 58.3B instructions (1098 checkpoints, same
  frames, draws and GPU packets). Fixed: a JIT segment resumed after an
  Asyncify rewind re-added its instruction count, which made the guest clock
  depend on host timing.
- Infinite kernel waits with every thread blocked now let guest time pass
  (up to 10 s) so timers and vblank can wake threads, instead of stopping as
  a deadlock.
- Shader path: Xenia SpirvShaderTranslator → Naga → WGSL. All shaders seen
  during loading compile in Chromium WebGPU (SwiftShader).

## Playable: speed, sound, controls, WebGPU picture (2026-12-28)
Banjo-Tooie now runs from launch through the menus and the opening into Spiral
Mountain with sound. Speeds are CPU frames per second with nothing drawn, in
Node on a 2-core cloud machine (deterministic clock, 1 ns per instruction);
the machine is shared, so they vary by about 15 %.

| Scene | Before | Now |
| --- | --- | --- |
| Title flyover | 28-40 | 60-85 |
| Opening scenes | 28-30 | 50-70 |
| Spiral Mountain, playing | 11 | 23-26 |

The game itself never shows more than 30 frames per second. Not measured: any
real GPU, phone or Mac (Chromium here draws with SwiftShader, on the CPU).

CPU
- Multiply-add, dot products, vector multiply / divide / convert / pack /
  unpack, square roots and vector tests are generated code. They went to the
  HIR executor one at a time, over a third of the time spent in gameplay.
  `fmadd` stays exactly fused: the product of two singles is exact in a double.
- A call from compiled code to compiled code is one step (it was seven);
  `blr` is checked inline; `__savegprlr` / `__restgprlr` are one helper call;
  tail calls run from a memo.
- Loads and stores look up one flat table (`RefreshFastPage`) instead of
  walking two levels and testing four conditions.
- `LOAD_ALU_CONSTANT` no longer clears 80 KB, and a draw copies only the
  registers written since the last one.

- Fixed: a wait that was left to the page also ran in the emulator, and when
  the time slice ended at the same moment the thread was switched twice and the
  core crashed (`test-guest-fiber-spin-wait`).

- Second pass, about 5 % on guest code: accesses at fixed distances from one
  base register share one page lookup (`PlanWindows`), and values known to be
  singles stay in f32 locals (`IsNarrow`).
- In the page only, about 15 % more frames: five debug lines per timer
  interrupt (500 a second) are off, draws read their index buffer in one go,
  and the clock is read less often.
- With a guest clock near the real speed (0.5 ns per instruction) Spiral
  Mountain needs 55M instructions a frame, 35-43 frames per second here; in
  Chromium on the same machine the page shows 20-30.

WebGPU
- Render targets are as tall as the EDRAM they have (1280x256 for a tile, was
  1280x2560); draws that use some of the bound targets keep them bound; clears
  become load operations; uploads and texture loads run before the frame when
  nothing in it used the old bytes. A scene of 341 draws went from 40 render
  passes to 9.
- Fixed: a tile's color came out as the depth buffer; decals (paths) were
  missing, because polygon offsets were not applied.

Sound
- The render driver callback runs on a guest thread and may wait; XMA is
  decoded with FFmpeg; an AudioWorklet plays a 48 kHz ring.

Controls
- `runtime/game-input.js`: touch overlay only where a finger is used, D-pad,
  sliding, swipe camera; keyboard and mouse with rebinding; controllers with
  analog triggers, rumble, hot-plug, four players.

Tests: `test-guest-jit-differential` (138 instructions), `test-webgpu-render-passes`,
`test-title-audio`, `test-xma-decoder`, `test-game-input-browser`,
`test-guest-fiber-spin-wait`, `test-guest-jit-sequences`.
The native app has the same renderer changes; they pass a compile check on
Linux only.

## Loading time, memory and big-title limits (2026-12-28)
Measured with original synthetic titles (`tests/support/synthetic-title.mjs`,
no game data) on a desktop: Node, and headless Chromium through the page's ISO
launch path. No retail game and no phone was used for these numbers.

| What | Before | Now |
| --- | --- | --- |
| Reading a file from the disc | every part not read yet restarted the whole boot; a 110 MiB file: 129 restarts, then failure | one boot; 110 MiB in about 0.5 s |
| Fragmented STFS file, 2000 blocks | 7997 file requests | 826 (contiguous files: 1) |
| Allocate and free 4 MiB, 150 times | +577 MiB, never returned | +0 |
| Reserve 384 MiB, use none of it | +363 MiB | +0 (pages are backed on first write) |
| 64 KiB-page allocations, each freed | address space gone after 64 | no limit reached |
| Guest threads created over a run | hang after 31 | 100 of 100 (64 at once) |
| Loop in a thread's own start routine | interpreted for ever: 10.0 s | compiled: 0.31 s |
| LZX executables | refused above 256 KiB | 32 MiB image boots |
| Executable image / kernel imports | 256 page groups / 256 | 4096 / 2048 |
| WebGPU textures | kept for ever | freed at 384/768 MiB (phones 128/256) |
| Second launch, core download | 4 MB again | revalidated, not downloaded |

- Disc reads now suspend the guest thread (Asyncify) until the bytes arrive
  (`GuestFiberHostIoWait`); an older deployed core falls back to restarts.
- A run ended by a trap left its translation in the cache, where the next
  title could run it: `ResetTranslationCache` now detaches such entries.
- Tests: `test-guest-memory-release`, `test-gpu-texture-memory-limit`,
  `test-stfs-streaming-source`, `test-synthetic-title-boot`.
- Native app: shares the core changes and has matching edits in `native/`.
  Those files pass a compile check on Linux only; build in Xcode before use.
- Not addressed: the native CPU speed (interpreter, about 11 MIPS).

## Fixed: Swap stall at ~58B instructions
Root cause: the command processor ignored PM4 type-3 predication. D3D
predicated tiling replays each frame's command buffer once per screen bin,
and packets meant for one bin (including D3D's GPU-to-CPU deferred callback
requests) ran in every pass. Each extra callback made D3D's worker thread
queue another frame, the ring backlog outgrew the vblank-paced swaps, and
the main thread waited forever for its frame. Ported Xenia's check
(`ExecutePacketType3`: skip predicated packets when `bin_select & bin_mask`
is 0, never run a predicated swap).

After the fix (deterministic headless runs):
- 90B instructions: 2551 frames (VdSwap), was stuck at ~1542.
- 120B instructions: 3067 frames; the title polls the controller every
  frame (XamInputGetState 4056 calls by 90B, was 20).
- Frame at 61B: the Rare logo intro renders (software renderer).

## Verified: title screen, input and main menu
Headless deterministic run (`run-title --deterministic 1000`), software
renderer, controller input injected with `--press`:
- 61B instructions: Rare logo intro.
- 80B: title screen ("PRESS START TO PLAY") over a moving 3D flythrough.
- Start at 80B: the title asks "Gamer profile not online" (offline profile);
  the player's answer is passed back (`--dialog-button 1` = "Continue
  playing offline"; in the browser the page shows the dialog).
- 82B: main menu, Banjo's room, rendered in 3D.
- 85B: "Trial game" notice (the default license is trial, as in Xenia).
- 90B: "PRESS A TO PLAY THE GAME"; frames change every second and the run
  reaches its instruction limit with no blocker.

Fixed on the way (each with a kernel services test):
- XamShowMessageBoxUI (headless focused button, or the player's answer).
- XamUserCreateAchievementEnumerator (title XDBF via Xenia xdbf_utils).
- XexGetProcedureAddress (kernel export trampolines),
  XamContentAggregateCreateEnumerator, XamGetPrivateEnumStructureFromHandle
  (guest X_KENUMERATOR objects), XamTaskSchedule.
- A thread's exit left the kernel service status at "terminal" and the next
  thread resuming mid-sleep returned it, ending the run.

## Verified: in-game in Spiral Mountain
Same headless run, continued: A at "PRESS A TO PLAY THE GAME" starts the
opening cutscene (rainy night, "B SKIP"); B skips it, and by 108B the game
is in Spiral Mountain (first level) with the HUD (health honeycombs), the
"SPIRAL MOUNTAIN" title and in-game dialogue; frames keep changing to the
115B instruction limit (3268 frames presented).

Two scheduler bugs blocked it (single host thread running all guest
threads as fibers):
- Least-run-first scheduling starved the busy main thread: a timer thread
  looping Sleep(0) around a critical section kept winning, and the main
  thread waited ~50B instructions for the lock. Lag is now bounded (8
  quanta), as CFS bounds it.
- The HIR interpreter polled for interrupts and preemption only at guest
  calls. A function called once that loops waiting for another thread ran
  10B instructions without letting that thread run. It now polls every 4096
  instructions, as the guest JIT polls on backward branches.
Headless message-box answers are now given inside the call
(`--dialog-button`), so runs no longer depend on host timing.

Known visual issue: Banjo's own model renders incompletely (small,
fragmented); the level, HUD and other characters render.

## Verified: player control in gameplay
Continuing the same run: A clears the Bottles dialogue (116-120B), then the
left stick held forward (`--stick 122000:126000:0:1`) walks Banjo along the
path in Spiral Mountain: the camera follows him past Bottles (124B) and by
127B he has reached the boulder pit, which triggers the next dialogue.
Frames keep changing to the 127.5B instruction limit (3607 frames).

## Step 1: CPU speed (in progress)
Benchmark: Banjo-Tooie, first 30B guest instructions headless
(`run-title --max-minstr 30000 --render-from-minstr 999999 --deterministic
1000`), same container, Node 22. MIPS = guest instructions per second.

| Change | MIPS | Cache misses |
| --- | --- | --- |
| Baseline (start of step 1) | 274 | — |
| No per-call `PPCContext` zeroing | 355 | 19.6k |
| Native vector compares in the JIT | 347 | — |
| Flat executable-page generation table; guest function object only on a miss | 355 | 19.6k |
| Ring-buffer call/stack history (was a 32-entry shift per call); cached epilogue signature per tail target | 387 | 20.6k |
| Compiled-only tier: an evicted translation keeps its compiled code (when it holds no HIR pointers) and runs again without retranslating or recompiling | 503–543 | 2.7k |
| Small fast path for plain calls that hit the cache; interpreter kept out of the per-call entry; one read for `__restgprlr` register restores; cheap 64-bit key hash | 642 | 2.7k |
| Memo of cache lookups (99.9% hit; neutral); build at `-O3` instead of `-O2` | 663–671 | 2.7k |

What the profile showed: 74.5M guest calls in 30B instructions. The
translation cache (192 MiB of HIR) holds ~1000 functions, fewer than one
frame touches, so per-frame functions were evicted and retranslated and
recompiled 100+ times each. The JIT's function table only grows, so every
recompile also leaked a module. The compiled-only tier fixes both. Only
0.11% of instructions are interpreted (interior entries and cold code).
The cache budget is now checked against real arena bytes (Xenia's `Arena`
chunks), not an estimate. Wasm memory at 30B: 668 MiB.

Benchmark noise between identical runs is about ±4%.

Next: cut the per-call path (JIT → resolver → cache → executor → JIT), which
is now the largest cost: 74.5M guest calls go through ~10 host frames each,
all instrumented by Asyncify for guest-thread fibers.

## Step 2: WebGPU renderer (in progress)
A port of Xenia's Vulkan backend (docs/gpu/WEBGPU_BACKEND.md).

- **Core side:** records a command stream.
- **Replay:** `render360-webgpu-backend.mjs` replays it into WebGPU.
- **Shaders:** Xenia's SPIR-V shader translator, converted to WGSL by Naga.
- **Vertex fetch:** read from a 512 MiB shared memory buffer.
- **Texture cache:** a port of `TextureCache`/`VulkanTextureCache`. Xenia's own texture load compute shaders do the untiling and format conversion.
- **Resolves:** the host render targets owning the tiles are dumped into an EDRAM buffer. Xenia's resolve copy shaders then write shared memory.

Measured on a Banjo-Tooie main menu capture (2 frames; headless Chromium, SwiftShader):

| Stage | Draws replayed | Validation errors | Result |
| --- | --- | --- | --- |
| Draw path, placeholder textures | 1390 | 0 | geometry only |
| Texture cache | 2400 | 0 | 144 textures loaded, menu art and text correct |

The menu is drawn in screen tiles (predicated tiling) and assembled by
resolves, so the presented frame needs the resolve path.

The default wherever the browser has WebGPU (`?gpu=software` selects the
software renderer): the software renderer then does no work, and each frame
presents the swapped front buffer from the GPU.

## Tests (latest build)
- Regression runner: 14 tests fail, the same ones as before this work
  (fpu/vmx/wasm-backend probes, guest-control, translation probe, extracted-XEX
  GPU traffic, two that need build outputs); all others pass.
- Xenia PPC instruction suite with JIT forced: pass (1398 tests, 1406
  functions compiled).
- Guest JIT differential test: pass (138 instructions, over 80,000 cases).
- `test-translation-window-consistency.mjs` fails before the window fix and
  passes after it.
- `test-xenos-predication.mjs` fails before the predication fix and passes
  after it.

## Native iOS app on the iPhone 11 (2026-10-17)

Native app (`ios/`, SwiftUI + Metal, core from `native/build-native.sh`), signed
with the free Personal Team, installed with `devicectl`; see `docs/IOS_APP.md`.
Interpreter only (no arm64 JIT backend exists yet).

Measured, Banjo-Tooie (host clock, phone telemetry to `tools/telemetry-server.py`):

| Device | Run | Guest instr. | Frames | MIPS | Memory used / free | Thermal |
| --- | --- | --- | --- | --- | --- | --- |
| iPhone 11 | 94 s, then stopped from the app | 867M | 92 (VdSwap, 1280x720) | 11-13 cool, 5.8 once "serious" | 532 MB / 1816 MB | serious |
| 2018 MBP (native run-title, `--deterministic 1000`) | 554 s | 5000M | 132 | 9.0 | – | – |

- Entitlements on the signed app: increased-memory-limit granted (≈2.1 GB
  available at start); extended-virtual-addressing is not available to a free team.
- JIT probe on the phone: not available (no StikDebug).
- Game FPS ≈ 1, emulation speed ≈ 1% of real time: the 30 FPS bar is far off.
  Limit: CPU (interpreted PPC); gameplay (~127B instructions) is hours away.
- Fixed on the way: the play view booted the core twice; `MMIOHandler` null
  lookup (wasm read zeros); ~20 r360_* exports truncated 64-bit pointers.

Next: profile the native interpreter (9-13 MIPS is low even for an
interpreter), then an arm64 backend for JIT-enabled devices. Watch Dogs /
ReXGlue manifest not started.
