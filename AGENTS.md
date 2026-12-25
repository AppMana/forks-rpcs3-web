# Agent Guidelines (`rpcs3-web`)

## 1. Context Hygiene & Prohibited File Operations
- **NEVER search (`grep`) or read (`read_file`) minified or compiled build artifacts**:
  - Do **NOT** read or grep inside:
    - `web/dist/**`
    - `web/public/core/*.mjs` or `web/public/core/**/*.mjs` (Emscripten-generated minified glue)
    - `web/public/firmware-wasm/**` or `web/public/local-aot/**`
    - `build-*/**`
    - Raw `.cpuprofile`, Chrome `.trace.json`, or multi-megabyte `report.json` files
- **Inspect and edit only human-authored source files**:
  - C++ core & HLE: `rpcs3/**`, `Utilities/**`
  - Static recompiler & SPU/PPU lifters: `ps3recomp/**`
  - Web runtime & workers: `web/src/**`, `web/scripts/**`, `web/public/rpcs3-*.mjs`, `web/public/runtime-smoke-worker.mjs`
- **Keep command & telemetry outputs compact (`< 2 KB`)**:
  - Redirect build and test stdout/stderr to logs and inspect only summary lines (`tail -n 20`). Use `/tmp` only for disposable output. Keep reproduction inputs, failures and compact evidence under `test-results/workstream-evidence/`.
  - Use `gameplay-summary.json`, `*.summary.txt`, and `node web/scripts/query-profile.mjs` to query CPU profiles, Chrome traces, and reports without loading multi-megabyte JSON into context.
- **Targeted `read_file` & Zero Ad-Hoc One-Liners**:
  - Always use `grep -n` to locate exact symbol or line numbers before calling `read_file` with a tight 30–60 line range instead of paging through large files in 200-line chunks.
  - Do **NOT** write ad-hoc inline `node -e` or `python3 -c` scripts; add permanent, reusable CLI flags to `web/scripts/*.mjs` or `ps3recomp`.
  - Do **NOT** use manual `rm -f` or manual `cp` to work around build or cache tooling; rely on content-hash (`sourceHash`) cache invalidation in `ps3recomp` and CMake `POST_BUILD` auto-staging.

## 2. Core Architecture Directives
1. **JSPI Focus**:
   - Target the JSPI build (`build-rpcs3-web-jspi`, `--jspi`, `RPCS3_CORE=jspi`). Do not spend build/test cycles on non-JSPI Asyncify builds unless explicitly requested.
2. **Desktop Wasm == Browser Wasm Parity**:
   - The static recompilation pipeline, HLE backends, and WebGPU renderer must behave identically on native Linux desktop (`node web/scripts/run-desktop-wasm.mjs --jspi` using Dawn Vulkan WebGPU) and in Chrome (`node web/scripts/run-gameplay-sequence.mjs`).
3. **HLE-First Everywhere (PPU & SPU)**:
   - **PPU / Firmware `.sprx`**: Prefer complete RPCS3 implementations through `g_prx_list` / `libraries_control` / `StaticHLE` and `env.rpcs3_hle_call`. A registered stub is unfinished firmware work. Implement its behavior and any shared module state before switching callers.
   - **SPU HLE + WebGPU Compute (`WGSL`)**:
     - High-level emulate SPU workloads wherever possible (intercepting SDK SPU tasks/codecs/SPURS workloads at the HLE boundary).
     - Compile SPU programs AOT into equivalent **WebGPU Compute Shaders (`WGSL`)** backed by a reusable WGSL SPU shader library (`web/public/rpcs3-spu-wgsl.mjs`) implementing 128-bit SIMD vector intrinsics, Local Store access, DMA staging, and common SPU kernels.
   - **Zero Interpretation**: Keep PPU interpretation at `0` (`ppuInstructions: 0`) and eliminate SPU interpretation through HLE + AOT compilation.

## 3. Sol's optimization workstream

**Expand the PS3 compatibility SDK in RPCS3.** Recompile the game's PPU and SPU binaries offline against it. Each optimization pass should replace a measured firmware or SDK operation with reusable host code. When an implementation is missing, write it. When one already exists, check why the AOT linker or SPU runtime still executes the guest implementation and fix that path.

### Pick and implement a firmware operation

1. Start with a cold interactive 3D profile. For each expensive frame, trace the waiting consumer to the producer that releases it. Attribute work to firmware, embedded SDK code, game code or the host. Rank operations by time they can remove from the frame, including p95/p99 stalls. A DMA sample or guest PC alone cannot establish ownership.
2. Start with the SPURS job manager, kernel scheduling, taskset dispatch and system service as a whole. Recover operations such as submit, select, run, wait and retire before instruction lowering. Preserve game jobs on offline AOT. Then address fiber scheduling, LV2 synchronization, GCM shared state and RSX batch submission in measured order. Include statically linked SDK routines when identity and semantics are verified. Do not assume a PPU import eliminates the SPU policy behind it.
3. Define the operation's inputs, outputs, errors, shared state and synchronization from the guest implementation and normal RPCS3. Implement the complete operation at the highest verified boundary. For SPURS, preserve descriptor ownership, local store, transfer order, tags, fences, signals and wakeups. For GCM, migrate shared mapping and FIFO state together with the APIs that read and write it.
4. Bind by verified module/export or SDK program identity and ABI. Keep unsupported variants on offline guest AOT. Never patch generated outputs, special-case game addresses or input values, invent successful returns, skip jobs or introduce runtime compilation. Use WebGPU for substantial parallel operations, accounting for staging, synchronization and readback.
5. Prove the call was replaced. Check the link result, count actual HLE calls and remaining guest executions, and compare outputs and side effects against guest AOT with the HLE disabled. Add regression tests for normal, boundary, error and concurrency cases. Record any remaining guest dependencies and the next missing behavior.

### Audit before activating a provider

Run `node web/scripts/query-profile.mjs <link-report.json> --importer EBOOT --top 5`. Compare binding counts with downstream dependencies and actual execution. Unverified HLE needs an audit. Inspect stubs, ignored errors, missing wakeups, disabled registrations, partial state writes, resource ownership and calls back into firmware. Audit the affected ABI across PPU, SPU and RSX together. Keep incomplete paths disabled until differential tests pass. Recheck the first divergent job if the cold and restored workloads differ.

### Keep correctness investigations focused

For the descriptor corruption, compare the **first divergent job** across normal native RPCS3 and browser AOT. Match job identity and generation across relocated memory. Follow publication, dispatch, consumption, completion and reuse. Reduce a confirmed ordering violation to a regression test. Never mask it with a pointer filter, sleep or weaker DMA semantics.

For firmware-only experiments, run `node web/scripts/build-prx-aot-overlay.mjs BASE_INDEX LIBRARY.sprx OUTPUT_DIR`. Point the replay at the new `prx.json` and keep its game PPU and SPU bundles. Use the full stock ISO build for final acceptance.

If an experiment fails to improve frame times or explain a divergence, record the result and change the hypothesis. Revisit individual DMA copies, region sizes or instruction-level GPU dispatch only with new evidence. Keep the firmware implementation work moving while long controls run.

### Verify the goal

- Use a fresh stock LBP2 ISO build without captured code or manual fixes. Audit unresolved imports and remaining guest firmware. Run strict JSPI with zero PPU and SPU interpretation. Native RPCS3 LLVM is the behavioral reference only.
- Compare HLE off/on with the same bundle where possible, settings, input trace and machine load. Use a single Start in the intro. Confirm active 3D through input response, game state and draw activity. Exclude video, menus and pauses. Use checkpoints for diagnosis and confirm gains from cold boot.
- Screen over 600 active flips, then verify **at least 30 FPS over 6,000 active 3D flips in Chrome**. Report FPS, p95/p99 frame times, stalls, crashes and coverage. Separate profiling and shadow verification runs from timing runs.
- Compare applied inputs, game progression, job results and graphics at matched milestones against native RPCS3. Check the same workload on desktop JSPI with Dawn. A matching render replay alone cannot prove live gameplay parity.
- Commit and push source and tests. Put reproduction commands, evidence paths, before/after measurements, rejected approaches and unresolved risks in the commit message. Keep this file focused on instructions.
