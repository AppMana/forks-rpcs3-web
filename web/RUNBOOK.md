# RPCS3 Web Runbook

How the browser workstream is actually built, run, and measured. Everything
here works from a plain shell; the runners carry the known-good configuration
as defaults, so most commands need no env vars at all.

## Servers

Chrome lanes run headlessly from localhost. Start vite once:

```sh
cd web && npx vite --port 4175 --host 0.0.0.0
```

`http://127.0.0.1:4175` is the canonical URL (COOP/COEP enabled there). The
`rpcs3.appmana.com` ingress points back at this machine and is only needed
for the iPad, which requires HTTPS for the useful Wasm features.

## The one-command run

```sh
node web/scripts/run-gameplay-sequence.mjs
```

Defaults (all overridable by env): LBP2 ISO from OPFS, the monolithic static
core (`./core/static-lbp2-m64/rpcs3-lbp2-m64.mjs`), `firmware-wasm-m64`
prebuilt PRX index, strict AOT on, output under
`test-results/gameplay-sequence/<run-id>`. Useful overrides:

| Env | Meaning |
| --- | --- |
| `RPCS3_OUT=DIR` | report/summary output directory |
| `RPCS3_FRAMES=N` | frames to run (default 5300) |
| `RPCS3_STRICT_AOT=0` | tiered mode: static PPU + prebuilt firmware + SPU interpreter fallback |
| `RPCS3_PPU_JIT=1` | also enable the PPU block-JIT tier (needs `RPCS3_STRICT_AOT=0`) |
| `RPCS3_SPU_SINGLE_BLOCK=1` | one compiled SPU entry per dispatch (fault isolation) |
| `RPCS3_SPU_FALLBACK_HIST=1` | record per-PC AOT fallback histogram |
| `RPCS3_CAPTURE_SPU_FAULT=1 RPCS3_CAPTURE_SPU_DMA=out.ls` | dump an SPU thread's full local store on AOT continuation failure |
| `RPCS3_DIAGNOSTICS=1` | thread snapshots in progress events |
| `RPCS3_TITLE_AOT_DIR=DIR` | bundle lane instead of the monolithic core |
| `RPCS3_GAME=PATH` | other title / savestate (`.SAVESTAT[.zst]` restores) |

Checkpoint runs (skip cold boot): pass `--quick <gameplay-summary.json>` or
`--resume <gameplay-summary.json>` as argv; the runner restores the savestate
recorded in that summary and replays its input trace.

The session defaults baked into `run-hardware-acceptance.mjs` /
`rpcs3-runtime-session.mjs` (the stack every measurement below used): SPURS
handler HLE on, fiber context HLE on, accurate SPU DMA on, PPU inline writes
on, MLAA `hle` + GPU MLAA on, SPU execution slices off, direct renderer +
bind-group cache on.

## Builds

### Fast iteration loop (read this first)

The loop that works, from the session that built this stack:

1. **Core changes:** `cmake --build build-rpcs3-web-jspi --target
   rpcs3_web_runtime -j 32` directly against the configured tree (ccache
   on). Do not route iteration through `build-rpcs3-core.sh` or a title
   rebuild; those are for producing deliverables, not for finding errors.
2. **Bundle/SPU changes:** incremental `build-rpcs3-native/bin/ps3recomp`
   (its lift cache makes single-program work seconds), then the title
   builder re-links only what changed.
3. **Validation:** short runs from a checkpoint first —
   `RPCS3_SAVE_STATE_PATH=/opfs/rpcs3/savestates/lbp2-gameplay-current.SAVESTAT.zst
   node web/scripts/run-performance.mjs <game>` or
   `run-gameplay-sequence.mjs --resume <summary.json>`. Cold 6,000-flip
   runs are the acceptance gate, never the iteration step.
4. **One configuration source:** shared-memory limits live only in
   `web/public/rpcs3-wasm-memory.mjs`; CMake parses it, the recompilers
   get it as compile definitions, and the JS tooling imports it. Policy
   defaults (DMA accuracy, handler HLE, WGSL) live in
   `run-hardware-acceptance.mjs`'s session defaults and nowhere else.

Monolithic static title (PPU + SPU archives linked into one core). Finds
Emscripten itself (`~/.cache/emsdk-6.0.8`, or `RPCS3_WEB_EMSDK`):

```sh
node web/scripts/build-monolithic-title.mjs \
  --disc=.cache/desktop-opfs/games/lbp2.iso \
  --firmware=.cache/desktop-opfs/rpcs3/dev_flash \
  --out=/tmp/lbp2-m64 --name=lbp2-m64 \
  --fast-link --memory64 --no-spu-prune-unused \
  --spu-overlays=/tmp/kernel-ls/overlays.json
```

Notes that cost hours when missed:

- `--fast-link` always in the loop; Binaryen `-O3` is slow and marginal.
- `--memory64` must reach three places, all wired now: ps3recomp's IR target
  (via the `RPCS3_WASM64=1` env the builder sets), the SPU bundler's clang
  target, and the core's CMake config. The lift cache keeps wasm64 keys;
  wasm32 lifts get a `-wasm32` suffix so the targets never share an entry.
- After this build, plain `cmake --build build-rpcs3-web-static-lbp2-m64
  --target rpcs3_web_runtime -j 32` relinks core-only changes; the configured
  build dir already carries `RPCS3_WEB_FAST_LINK=ON` and
  `RPCS3_WEB_MEMORY64=ON`. The staged core under
  `web/public/core/static-lbp2-m64/` is a symlink into that build dir.
- Incremental SPU work (one fault LS at a time, no full rebuild):
  `build-rpcs3-native/bin/ps3recomp spu-ir <file.ls> --entry 0x848
  --follow-direct --verify-image`, then re-run the title builder (lifts are
  cached; only new programs lower and link).

Bundle lane (per-title AOT bundles loaded at runtime):

```sh
node web/scripts/build-title-aot.mjs --firmware=.cache/desktop-opfs/rpcs3/dev_flash \
  --disc=.cache/desktop-opfs/games/tekken6.iso --out=web/public/local-aot/tekken6-stock \
  --game-runtime-firmware
RPCS3_TITLE_AOT_DIR=local-aot/lbp2-stock-cfltu RPCS3_CORE=profile-jspi \
  node web/scripts/run-gameplay-sequence.mjs
```

`RPCS3_TITLE_AOT_DIR` is resolved relative to `web/public`, so pass the
`local-aot/...` path, not an absolute one.

Debug/profile lane (symbolized wasm32 — the lane to debug on; the memory64
lanes are parked until their early faults are fixed):

```sh
RPCS3_WEB_JSPI=1 RPCS3_WEB_PROFILE=1 RPCS3_WEB_FAST_LINK=1 \
  web/scripts/build-rpcs3-core.sh   # stages web/public/core/profile-jspi/
RPCS3_CORE=profile-jspi RPCS3_TITLE_AOT_DIR=local-aot/lbp2-stock-cfltu \
  node web/scripts/run-gameplay-sequence.mjs
```

- `RPCS3_WEB_MEMORY64` defaults OFF in `build-rpcs3-core.sh` (it used to
  default ON in CMake, silently making every lane memory64 and breaking the
  wasm32 LLVM compiler link). The monolithic title build passes `--memory64`
  itself.
- The wasm32 heap cap is 4 GiB (`RPCS3_WEB_MAXIMUM_MEMORY`, plus
  `--max-memory` in the recompilers): Tekken 6's working set exceeds the old
  2 GiB cap and aborted in mimalloc. Every side module sharing the memory
  must declare the same maximum, so changing the cap invalidates existing
  bundles until they are rebuilt.
- The profile core keeps `--profiling-funcs`/`-g1` for named stacks in
  Chrome's CDP Profiler. Emscripten `--cpuprofiler` was removed: its glue
  needs `setInterval` in a context that lacks it and crashed at startup.
- Save/restore around a fault: add `RPCS3_SAVE_STATE=1` to a run that gets
  close, then `node web/scripts/run-gameplay-sequence.mjs --resume
  <out>/gameplay-summary.json` with `RPCS3_CAPTURE_SPU_FAULT=1
  RPCS3_CAPTURE_SPU_DMA=<out>.ls` armed.
- Cold-boot LBP2 faults near flip ~3511 (SPU DMA reading a float payload as
  an EA) are timing-sensitive: the slower profile core and restored states
  pass the same stretch. Treat restored-run divergence as a separate check.
- A differential implicated the SPURS **handler HLE** in the cold stalls
  (PPU waits in `cellSpursGetWorkloadInfo` / `sys_semaphore_wait`, SPU
  threads idle), but later samples passed with it on: the fault is an
  intermittent cold-boot race in the SPURS job system (roughly flips
  3,500-4,700), not a deterministic handler park. The handler HLE is
  opt-in (`RPCS3_SPURS_HANDLER_HLE=1`) until the race is root-caused;
  the default runs the firmware handler.

Firmware PRX index (`firmware-wasm-m64`): `RPCS3_WASM64=1
build-rpcs3-native/bin/ps3recomp firmware <dev_flash>/sys/external -o <out>
--return-dispatch --link-hle-exports --inline-writes -j 32`, or
`node web/scripts/build-prx-aot-overlay.mjs BASE_INDEX LIBRARY.sprx OUT_DIR`
for a single library. The runtime reads the codegen policy from the index
itself; a policy mismatch is a hard failure, not a silent degrade.

Generic JSPI core (non-static): `RPCS3_WEB_JSPI=1 RPCS3_WEB_FAST_LINK=1
web/scripts/build-rpcs3-core.sh`.

Desktop Dawn parity lane (never the benchmark lane):
`node web/scripts/run-desktop-wasm.mjs --jspi --strict-aot --title-aot-dir <dir>`.

## Games and OPFS

Host ISOs are symlinked in `.cache/desktop-opfs/games/` (`lbp2.iso`,
`tekken6.iso`, `gow3.iso`, `sotc.iso`, `lbp1.iso`). Chrome reads them from the
persistent profile's OPFS (`~/.cache/rpcs3-web-chrome-profile`):

```sh
node web/scripts/inspect-opfs.mjs games            # list staged files/sizes
node web/scripts/import-host-opfs.mjs <host-file> <opfs-path>   # stage a file
```

Gotcha: the staged LBP2 image lives at
`/opfs/games/LittleBigPlanet 2 - Special Edition (USA) (En,Fr,Es,Pt).iso/LittleBigPlanet 2 - Special Edition (USA) (En,Fr,Es,Pt).iso`
(a directory named like the ISO containing the file). Booting the directory
path makes RPCS3 report `is iso archive = 0` and boot nothing. The runner's
default already points at the file. Each Chrome profile has its own OPFS;
`RPCS3_CHROME_PROFILE` selects it.

## Profiling (built-in tooling only)

- Frame times come from Chrome's rAF presented-frame records in the report
  (`chromeFrames`), falling back to per-flip engine timings; engine flips and
  presented frames are the same sequence.
- Summarize a run: `node web/scripts/query-profile.mjs <report.json>` (FPS is
  computed over full elapsed gameplay time; the observed-intervals number is
  shown separately, labeled).
- CPU profiles: `RPCS3_CPU_PROFILE=<out.cpuprofile>` on the run; query with
  `node web/scripts/query-profile.mjs <file.cpuprofile>`. The profile core
  keeps function names (`--profiling-funcs`) for Chrome's CDP Profiler.

## Tests

```sh
node --test web/scripts/query-profile.test.mjs \
  web/scripts/descriptor-timeline.test.mjs \
  web/scripts/memory64-readiness.test.mjs
```

## Failure reading

Failed reports carry `result.rpcs3Log`: the decisive RPCS3 log lines (boot,
errors, thread events) filtered from the persisted OPFS log, plus
`result.spuFallbackReport` when `RPCS3_SPU_FALLBACK_HIST=1`. A boot that
returns in ~100 ms with `BootGame=0` is a *successful* boot enum value
(`no_errors`); check `frames` and the log tail before assuming boot failed.

## Debugging playbook (how the SPURS stall was pinned)

Worked example, in the order that actually produced signal. Do not change
code before step 4 gives you a theory; every hour spent compiling ahead of
a theory was wasted in this workstream.

1. **Fix the measurement before measuring.** Pick one lane, one core, one
   window (cold flips 3400-6000 from `report.json` frame `hostTimeMs`), and
   only compare like with like. Whole-run FPS includes boot and AOT
   population; Dawn (Node) and Chrome numbers are never comparable; a
   savestate-resumed window runs faster because assets are resident.
2. **Make the failure named, not anonymous.** The plain core reports
   `Uncaught RuntimeError: unreachable`; the profile core
   (`RPCS3_CORE=profile-jspi`) names functions in the same stack (that is
   how a "crash" turned out to be a mimalloc heap-cap abort, and how the
   flip-3511 fault became `SPU DMA ... eal=0x3f800000 pc=0x90a4`).
3. **For a hang, read the stall snapshot, not the log tail.** The report's
   `runtime-stall-snapshot` event lists every PPU thread's current/last
   syscall and every SPU kernel (`pc`, `current`, `event-mask`,
   `pending-events`, `reservation`). Read it as producer/consumer: PPU
   workers in `sys_semaphore_wait` + main thread past
   `_cellGcmSetFlipCommand` = work outstanding; all kernels at
   `pc=0x11a8` (`MFC Events read`) = producers idle. The missing link
   between them is the bug; everything else is scenery.
4. **State the theory as a falsifiable sentence** ("the write that
   publishes new work does not wake the kernel's event wait on line
   0x156a7400"), then find the cheapest output that would kill it. Two
   stalls with the same snapshot signature outrank ten passes.
5. **Intermittent means sample, and one differential proves nothing.**
   The SPURS stall fails roughly half of cold runs in the 3400-4700
   window and passes the rest; the handler-HLE on/off "root cause" from a
   single pair of runs did not survive more samples. Change one default
   at a time, run cold, and count.
6. **Check the defaults before the code.** Session defaults live in
   `run-hardware-acceptance.mjs` (DMA accuracy, handler HLE, WGSL,
   renderer) and the staged evidence summaries record the configuration
   of every historical fast run (`test-results/workstream-evidence/`).
   The 28 FPS Dawn segment ran `accurate=0`. Restoring it on Chrome did
   not move the window (14.25 FPS) — the theory died in one run, which
   is the point: a cheap falsifiable test beats a day of profiling.
7. **Iterate on the fast loop only** (see "Fast iteration loop" under
   Builds): direct `cmake --build`, incremental `ps3recomp`,
   checkpoint-resumed `run-performance.mjs`. Cold 6,000-flip runs are
   the acceptance gate, not a debugging step.

## Debugging playbook 2: guest MMIO that "never happens" (SotC raw SPU boot)

Worked example: Shadow of the Colossus stalled at flip 0 because its
statically linked libsre writes the raw SPU's MFC proxy registers and
polls status before the first flip. The theory-driven route, in order:

1. **Establish the guest is legitimate before touching host code.** Run
   native RPCS3 on the same ISO (`HOME=/tmp/native-home
   QT_QPA_PLATFORM=offscreen build-rpcs3-native/bin/rpcs3 --headless
   --no-gui --benchmark-duration 90000 --benchmark-report
   /tmp/report.json /tmp/game-library/sotc.iso`; seed the config dir
   from `.cache/desktop-opfs/rpcs3`). If native reaches
   `cellGcmSetFlipHandler` in ~1 s, the guest sequence is correct and
   the bug is a web-path gap. Native is a differential reference, never
   a code source.
2. **Name the wait from evidence, not from the log tail.** The report's
   stall snapshot gives main's PC; `ps3recomp lift` + reading the lifted
   IR for that block shows the exact loop (which register field holds
   the address, which value releases it). Match IR blocks by guest PC
   (`__bb_0x…`), and remember context fields are `GPR = field - 3`.
3. **Distrust capped logs.** `browserConsole` keeps 62 lines; bounded
   `vm_log` probes keep the first N. A capped log that "shows the
   guest polling forever" may only show the first milliseconds — read
   the tail of an exported TT log (`RPCS3_OPFS_READ=cache/rpcs3/
   RPCS3.log RPCS3_OPFS_EXPORT=<out> node web/scripts/inspect-opfs.mjs
   cache`) and raise the cap *before* concluding a loop never exits.
   Sign conventions bit us twice: `size` in the translator is in bits
   (the >8 bswap tail does cover 32-bit), and a poll that branches on
   `slt` can loop on either polarity — read the branch targets
   (`__cond`/`__next`), never assume.
4. **Fix at the layer that owns the semantics.** The web page table
   has no page for raw SPU problem state (`0xE0000000`+), and compiled
   inline reads never reach a host fallback, so no host-side guard can
   see them. The durable fix mirrors desktop: `PPUTranslator` wasm
   mode emits `__read_maybe_mmio32`/`__write_maybe_mmio32` for
   functions matching `ppu_test_address_may_be_mmio` (compile-time
   only; RAM functions keep the inline fast path), bound in
   `rpcs3-ppu-aot-table.mjs` to core exports
   `rpcs3_web_vm_mmio_read32`/`write32`, which dispatch to
   `spu_thread::read_reg`/`write_reg` for
   `E0000000 ≤ addr−base < prob offset` and otherwise fall back to the
   raw memory helpers — the same byte-order contract as
   `rpcs3_web_vm_read32_raw`. The MMIO call must fall through to the
   normal read tail so the BE byte-swap still applies; returning early
   made the guest poll a wrong-signed status forever.
5. **A missing SPU program is a bundle coverage gap, not a runtime
   bug.** The fail-closed error names LS PC + opcode + image source
   word. Extract candidate images with `ps3recomp extract <file>
   --spu-ls-dir <dir>` (EBOOT, firmware PRXs — SotC's kernel 1 is
   `libsre.sprx` image `spu_0_pc_00818.ls`), verify the opcode word
   matches, then `ps3recomp spu-ir <image.ls> --entry <pc>
   --follow-direct` and merge via `build-spu-aot-bundle.mjs
   --base-manifest`. Programs reachable only by computed branches are
   missed by `--follow-direct`; a manifest overlay anchored on code
   bytes (signature = 4 BE words at a 16-aligned LS anchor, entries
   relative to it) links them on first dispatch
   (`spu_web_link_aot_overlay`). Jobs DMA-loaded by SPURS are already
   in the fault capture's LS dump: lift them straight from
   `/tmp/sotc-fault.ls` (entries at the DMA load base) and merge the
   same way. With that, SotC draws (flip 201) and chains
   `EBOOT → ICO.self`; two chained-boot bugs fell out of that and are
   fixed in `rpcs3_web_pre.js`: the prepared GPU worker must host
   *every* RSX thread (it returns to the idle pool on thread exit, so
   the spawn steering re-finds it by its `__rpcs3GpuDevice` mark and
   keeps it out of general circulation). Remaining SotC gap: the
   chained executable's import stubs (ICO.self `sys_process_exit`,
   descriptor-keyed) don't resolve on the second boot — the AOT import
   table appears to be populated for the first boot's modules only.

## Debugging playbook 3: boot contracts, "corrupt" memory that isn't, and the writer_lock

Three SotC/LBP2 investigations that are easy to redo wrong:

1. **Prove the loaded image before blaming it.** Temporary probes in
   `ppu_load_exec` (per-segment word samples + FNV CRC at thread
   creation, and the raw `prog.bin` bytes at the copy) showed the web
   segment image is byte-identical to native's (same CRCs). The
   "sparse seg2" is the real ELF content. If web/native CRCs match,
   the divergence is execution, not loading — stop digging in the
   loader. (Probes were removed after use; re-add them the same way
   if needed. Remember `be_t<u32>` needs unary `+`, not `.raw()`.)
2. **The liblv2 entry is a trap in both directions.** Desktop runs
   liblv2's `start` as the main-thread entry; the web HLE-first
   policy in `ppu_load_exec` forces `liblv2.sprx:hle`, so the main
   thread starts at the ELF entry with a host-injected
   `sys_initialize_tls`. Exempting liblv2 (letting it load LLE)
   boots it identically to native (entry OPD at `0x2150068`), but
   its start-to-game handoff then breaks: the helper at
   liblv2+0x44 loads the entry OPD and `bctr`s without forwarding
   r7–r10, and the firmware TLS-init state (r13) does not survive
   the transition, so the game's crt0 re-runs `sys_initialize_tls`
   with the entry-OPD address as the TLS image and poisons TLS.
   The old configuration (liblv2 HLE, host-injected TLS) boots
   SotC strictly further, so the exemption was reverted. Do not
   re-enable it without solving the handoff register protocol.
   Remaining SotC blocker in the shipping configuration: the SDK
   init walk at `0x13b908` executes with r2 = `0xeee80272` (a code
   segment word at `0x1c2fa4`) instead of the game TOC — some
   descriptor/OPD cell yields a wrong TOC for statically linked
   SDK code. Next step: watch the store to that descriptor cell
   or trace the indirect call that loads r2 into the walk.
3. **`vm::writer_lock` "used without cpu_flag::wait" is a scheduler
   invariant, not a lock bug.** A PPU thread registered in the VM
   range-lock protocol can resume from a sliced JSPI execution
   boundary with `cpu_flag::wait` already consumed by
   `check_state`; the next VM-mutating HLE call (here
   `cellSpursInitializeWithAttribute2`) then hits the upstream
   throw. Web-only fix in `writer_lock`: when the current thread
   is the registered one, restore `cpu_flag::wait` (mirroring
   `reservation_update`) instead of faulting; a slot naming a
   *different* logical thread on a pooled worker is foreign and
   also proceeds. Verified: LBP2 went from fatal-at-55-frames to
   6,484/6,500 frames completing. Native keeps the throw.

Native differential caveat: the native log only flushes on clean
exit, and the SPRX LLVM analysis phase takes 10+ minutes (seed
`/tmp/native-home` from `.cache/desktop-opfs/rpcs3`, prefer
interpreter decoders in its `config.yml`); upstream RPCS3 at
`e4a1919` boots Shadow.self to game-thread creation in ~17 s and
is the behavioral reference for the handoff protocol.

## SPURS descriptor race and the inline-execution direction

The remaining LBP2 defect is a reused-descriptor-slot generation race:
a job output PUT overwrites a guest job-descriptor slot before a
SPURS kernel GETs it (faults read EA 0 or float bits as an EA; stalls
are the same event at workload granularity). Audited and exonerated:
inline-store reservation notify, DMA GET liveness, WGSL writeback,
MFC fences, accurate-DMA mode, SPU chain budget. Evidence:
`test-results/workstream-evidence/cold-samples-2026-12-23.summary.txt`.

Stability configuration: the SPU chain budget is 16384
(`rpcs3/Emu/Cell/SPUThread.cpp`, non-slice branch). With 1024
(a pre-stash revert) long runs went 1 pass / 2 stalls / 1 fault
at 6,500 flips; with 16384 both the December binary and a fresh
build pass 6,500 consecutively (long9/10/12/13). Keep 16384;
execution slices ON also hurt (stall at 4,235), keep them off.

Fault mechanism confirmed end-to-end (run /tmp/long3, fault LS
/tmp/desc-f5.ls, timeline seq 21273-21302, flip 6217): kernel
thread 0x2000003 grabbed descriptor slot 0x135d0b00 at seq 21302
and read pure float payload (span matches the frozen LS dump
word-for-word). The same slot's previous grab (seq 21273, thread
0x2000001) read a good descriptor; between the two, job-output
PUTs (3456 bytes from 0x135d0000, pc 0x7f48) overwrote the ring
region and no descriptor publish intervened. Descriptors are
never DMA-published (0 descriptor-pattern PUTs in any timeline);
they are written by PPU stores, so the DMA timeline cannot see
the publish. The kernel segment table in LS (0x3de20, (size, EA)
pairs) took EA 0x3f800000 from the float generation. Refined
model: descriptors are persistent templates — only ~72-76 unique
(base, fingerprint) pairs across thousands of grabs, re-grabbed
by all five kernels as the design (1,451 duplicate grabs in
long3). The ring region doubles as a job work tile (3,456-byte
GET/PUT traffic from 0x135d0000), so a slot's guest generation
alternates descriptor/tile under chain control. The fault is a
kernel grabbing after the region switched to tile data with no
fresh publish in between. The gate is the PPU-written chain
stream entry the kernel consumed, which the DMA timeline cannot
see. Next diagnostic: identify the publisher PC with
RPCS3_WATCH_ADDRESS on the descriptor base (0x135d0b00) in an
armed run, then compare publish-store order against chain-entry
order at the fault window.

Structural fix (scoped, not yet built): EBOOT's cellSpurs submission
APIs are already HLE (`cellSpursRunJobChain` in `cellSpurs.cpp` only
sends the workload signal today). Correction (audit run
/tmp/audit2, 3,600 frames): job-chain *creation* crosses HLE
(spursJobChainHleCreations=1) but RunJobChain submissions do not —
the audit hooked there counted 0 chains while gameplay submitted
normally, so this title's submissions stay inside firmware/static
code and only surface as workload-flag writes and kernel grabs.
Inline execution therefore cannot hook RunJobChain for LBP2; the
submission-time walker stays built (gate
`RPCS3_SPURS_INLINE_AUDIT=1`, counters in every frame as
`spursInlineAudit`) for titles whose submissions do cross HLE, and
the LBP2 race must be attacked at the kernel-grab/DMA boundary with
descriptor-timeline event captures instead. At that boundary the host can walk
the submitted job-descriptor stream and execute short job binaries
synchronously on the calling thread, so no descriptor stays
published-but-unconsumed. Long or PPU-synchronizing jobs keep the
kernel path. The job-descriptor stream format is interpreted today
only by the guest jobmanager kernel (see its fetch loop around LS
0x4300-0x4900 in a fault LS dump); the host walker must match it, and
the "short" cutoff must come from a measured job-duration profile.

Descriptor facts established from captures (for the walker):
- The job chain is the standard SPURS command stream
  (`CellSpursJobOpcode` in `cellSpurs.h`); kernels grab one job
  descriptor per DMA GET (240 bytes for LBP2 = `sizeJobDescriptor`).
- Descriptor slots (e.g. guest `0x135d0a18`, `0x135d0b98`) cycle
  between a descriptor generation (leading segment EA list such as
  `0x135d0880`, `0x14d37980`, descending `0x1080` steps, then small
  counters) and a job-data generation (float payload). A walker must
  refuse the job-data generation, never interpret it.
- Kernel fetch loop (LS `0x4200-0x4900` in the fault dumps): copies
  the first 192 bytes of the descriptor, sums a u16 size array at
  descriptor+0xAE (9 entries), then issues chunked DMA fetches
  (routine at LS `0x4850`, caller at `0x4510`) per segment EA.
- Per-job durations are not exposed by existing telemetry
  (~251k SPU block dispatches/flip total), so the inline cutoff keys
  on the descriptor's static job-binary size instead.
- Ground-truth captures: `/tmp/lbp2-fc4.ls` and
  `/tmp/main-stacked-long3.ls` (kernel LS at faults), the per-flip
  slot words in `/tmp/desc-cap1/report.json` (`debugWords`), and the
  kernel images in `/tmp/kernel-ls/` (`kernel1.ls`, `kernel2.ls`,
  `entries.json` — entry 2120 is the kernel entry 0x848).
- Host walker, first piece: `web/scripts/spurs-job-descriptor.mjs`
  classifies a grabbed 240-byte buffer as descriptor / job-data /
  empty / unknown and parses segment EAs plus the +0xAE size array,
  refusing non-descriptor generations. Validated against the real
  captured flip-5298 words in `spurs-job-descriptor.test.mjs` (the
  size-array portion of that fixture is synthetic; the capture only
  sampled 27 words). Timeline ground truth (re-paired from
  /tmp/lbp2-desc1 at the real grab pc 0x8bd8, 3,711 grabs): the
  descriptor base is the GET transferEa; the watched slots
  (0x135d0a18/0x135d0b98) sit at descriptor+0x98, so earlier
  captures sampled from +0x98, not +0. Grab spans show EA-like
  words from +0x98. The +0xAE size array is relative to the
  kernel's LS work struct, not the guest descriptor (guest-side
  sums at +0xAE are implausible); the guest size location is open.
  All 3,711 grabs paired "noPublication": these slots are written
  SPU-side, never by tracked PPU publishes. Fetch semantics now verified from the fault LS:
  sizes are 8-byte units (chunk count shifted left by 3 into
  MFC_Size at 0x44a8), one MFC transfer caps at 0x800 units (16 KiB,
  limits at 0x4374), and the kernel walks its 9 EA/size pairs in
  lockstep (0x4550-0x4570); `planSegmentFetches` mirrors that. Open:
  the kernel reads segment EAs from +0x54 inside its own LS work
  struct (0x443c) — how that maps to the guest descriptor's leading
  EA run is not yet established. A full-slot capture
  (gameplay-2026-12-23T23-07-08-025Z, 60 words at 0x135c0b98, 4,179
  sampled flips) classified 3,809 job-data, 356 empty, 14 unknown,
  and 0 descriptor generations: descriptor generations are
  transient between flips, so per-flip sampling cannot settle the
  EA base. The classifier never called a float payload a
  descriptor, which is its safety property. Settling +0x54 needs
  DMA-event-time bytes (the descriptor-timeline publish/GET span),
  not flip sampling.
- Porting source: lift the kernel on demand with the native tool —
  `build-rpcs3-native/bin/ps3recomp spu-ir /tmp/kernel-ls/kernel1.ls -o OUT --entry 0x4200 --entry 0x4850 --entry 0x848 --follow-direct`
  (seconds; no wasm build). Each kernel function lifts to readable
  LLVM IR; the grab and chunk-copy functions are entries `0x4200`
  and `0x4850`.

Traps that each cost a run: the long-lived vite on port 4175 may be
serving a stale worktree (it served `/tmp/rpcs3-stacked/web` while
the main tree moved on, silently running an old core and worker);
before trusting a run, `curl -s http://127.0.0.1:4175/runtime-smoke-worker.mjs | grep -c <newsymbol>`
and check the vite process cwd. Restart it from `web/` on the same
port (OPFS is per-origin, so the port must not change). A reused
output directory leaves a stale
`report.json` (check mtimes before reading results); "Strict AOT could
not register" is explained one line earlier in `browserConsole`
(`rejected stale codegen policy: ... (need ...)` — firmware and title
manifests must agree); `LinkError: memory import has a larger maximum`
means the core and bundle disagree on the shared-memory maximum (one
source: `web/public/rpcs3-wasm-memory.mjs`); game paths are OPFS paths
(`/opfs/games/<name>.iso/<name>.iso`, directory and file). A stall in
the first ~100 flips with flips still arriving in `[rpcs3-progress]`
lines is a slow boot (AOT population), not the SPURS stall — check
whether `flip=` keeps moving before reaching for the snapshot.
