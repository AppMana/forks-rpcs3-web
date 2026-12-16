const registerWords = 128 * 4;
const fullLaneMap = Uint16Array.from({ length: registerWords }, (_, lane) => lane ^ 3);
const registerBytes = registerWords * 4;
const countersOffset = registerBytes + 256 * 1024;
const counterBytes = 16;
const noDispatch = 0xffffffff;

const swapWord = (word) =>
  ((word >>> 24) | ((word >>> 8) & 0xff00) | ((word << 8) & 0xff0000) | (word << 24)) >>> 0;

function restoreStores({ localStore, changes }) {
  for (const { index, before, after } of changes) {
    // A concurrent DMA can supersede a speculative store before AOT accepts the exit.
    Atomics.compareExchange(localStore, index, after, before);
  }
}

export function createSpuWgslDispatcher(entries) {
  const candidates = new Map();
  const uploadSlots = new Map();
  let maxStores = 0;
  for (const entry of entries) {
    const key = `${entry.entryPc}:${entry.inputWords[0]}`;
    const variants = candidates.get(key) ?? [];
    variants.push(entry);
    candidates.set(key, variants);
    maxStores = Math.max(maxStores, (entry.localWrites?.length ?? 0) + (entry.entryLocalWrites?.length ?? 0));
    for (const address of [...(entry.localReads ?? []), ...(entry.localWrites ?? [])]) {
      if (!uploadSlots.has(address)) uploadSlots.set(address, uploadSlots.size);
    }
  }
  // A verified region and its entry block can both match the local store.
  // Prefer the candidate that guarantees the most work per GPU readback.
  for (const variants of candidates.values()) {
    variants.sort((a, b) => (b.minCycles ?? 1) - (a.minCycles ?? 1)
      || (b.maxCycles ?? b.inputWords.length) - (a.maxCycles ?? a.inputWords.length));
  }

  let contextPromise;
  const createContext = async () => {
    if (!globalThis.navigator?.gpu) await globalThis.rpcs3InstallDesktopGpu?.();
    const adapter = await globalThis.navigator?.gpu?.requestAdapter();
    if (!adapter) return null;
    const device = await adapter.requestDevice();
    const { STORAGE, COPY_SRC, COPY_DST, MAP_READ } = GPUBufferUsage;
    const state = device.createBuffer({ size: countersOffset + counterBytes, usage: STORAGE | COPY_SRC | COPY_DST });
    const output = device.createBuffer({ size: registerBytes + counterBytes + maxStores * 16, usage: MAP_READ | COPY_DST });
    return {
      device, state, output, registers: new Uint32Array(registerWords), counters: new Uint32Array(4),
      uploadedRegisters: new Uint32Array(registerWords),
      uploadedLocalWords: new Uint32Array(uploadSlots.size * 4),
      uploadedLocalSlots: new Uint8Array(uploadSlots.size),
    };
  };

  async function loadPipeline(device, state, { entryPoint, url, localReads = [], localWrites = [], registers }) {
    const response = await fetch(url);
    if (!response.ok) throw new Error(`SPU WGSL fetch returned ${response.status}`);
    const shader = device.createShaderModule({ code: await response.text() });
    const pipeline = await device.createComputePipelineAsync({ layout: "auto", compute: { module: shader, entryPoint } });
    const bindGroup = device.createBindGroup({ layout: pipeline.getBindGroupLayout(0), entries: [{ binding: 0, resource: { buffer: state } }] });
    const localAccesses = [...new Set([...localReads, ...localWrites])].sort((a, b) => a - b);
    const localWords = localAccesses.length ? new Uint32Array(localAccesses.length * 4) : undefined;
    const localSlots = localAccesses.map((address) => uploadSlots.get(address));
    // WGSL puts the scalar in x. The SPU core stores that lane last.
    const laneMap = registers === undefined ? fullLaneMap : Uint16Array.from(
      { length: registers.length * 4 }, (_, lane) => registers[lane >>> 2] * 4 + ((lane & 3) ^ 3));
    const storeSnapshotOffsets = localWrites.map(address => localAccesses.indexOf(address) * 4);
    return { pipeline, bindGroup, localAccesses, localWords, localSlots, localWrites, storeSnapshotOffsets, laneMap };
  }

  let dispatchInProgress = false;
  let uploadedRegisterCount = 0;
  let pendingStores;
  const dispatch = async (heap, pc, gpr, ls, reportStats = false, verifyExit = false) => {
    if (dispatchInProgress || pendingStores) return noDispatch;
    const code = new DataView(heap().buffer, ls, 256 * 1024);
    const variants = candidates.get(`${pc}:${code.getUint32(pc)}`);
    const matchesBlock = ({ entryPc, inputWords }) => inputWords.every((word, i) => word === code.getUint32((entryPc + i * 4) & 0x3fffc));
    const matches = (entry) => matchesBlock(entry) && (entry.continuations?.every(matchesBlock) ?? true);
    const entry = variants?.find(matches);
    if (!entry) return noDispatch;

    dispatchInProgress = true;
    try {
      const context = await (contextPromise ??= createContext().catch(() => null));
      if (!context) return noDispatch;
      const { device, state, output, registers, counters, uploadedRegisters, uploadedLocalWords, uploadedLocalSlots } = context;
      const compiled = await (entry.compiled ??= loadPipeline(device, state, entry).catch(() => null));
      if (!compiled) return noDispatch;

      const gprWords = new Uint32Array(heap().buffer, gpr, registerWords);
      const { laneMap } = compiled;
      const entryReads = entry.entryLocalReads ?? [];
      const entryWrites = entry.entryLocalWrites ?? [];
      let { localAccesses, localWords, localSlots, localWrites, storeSnapshotOffsets } = compiled;
      const addressInputs = entryReads.length || entryWrites.length ? new Map() : null;
      if (addressInputs) {
        const resolveLocalAddress = ({ registers, scales, offset }) => {
          for (const [index, register] of registers.entries()) {
            const lane = register * 4 + 3;
            if (!addressInputs.has(lane)) addressInputs.set(lane, gprWords[lane]);
            offset += Math.imul(addressInputs.get(lane), scales?.[index] ?? 1);
          }
          return offset & 0x3fff0;
        };
        localWrites = [...new Set([...localWrites, ...entryWrites.map(resolveLocalAddress)])];
        if (localWrites.length) {
          const stores = new Set(localWrites);
          if ([entry, ...(entry.continuations ?? [])].some(({ entryPc, inputWords }) =>
            inputWords.some((_, index) => stores.has((entryPc + index * 4) & 0x3fff0)))) return noDispatch;
        }
        localAccesses = [...new Set([...localAccesses, ...localWrites, ...entryReads.map(resolveLocalAddress)])]
          .sort((a, b) => a - b);
        localWords = new Uint32Array(localAccesses.length * 4);
        localSlots = localAccesses.map(address => uploadSlots.get(address));
        storeSnapshotOffsets = localWrites.map(address => localAccesses.indexOf(address) * 4);
      }
      const transferWords = laneMap.length;
      const transferBytes = transferWords * 4;
      const storesOffset = transferBytes + counterBytes;
      const resultBytes = storesOffset + localWrites.length * 16;
      let firstRegisterChange = transferWords;
      let lastRegisterChange = -1;
      for (let lane = 0; lane < transferWords; lane++) {
        const value = gprWords[laneMap[lane]];
        registers[lane] = value;
        if (lane >= uploadedRegisterCount || value !== uploadedRegisters[lane]) {
          firstRegisterChange = Math.min(firstRegisterChange, lane);
          lastRegisterChange = lane;
        }
      }
      if (localWords) {
        // Snapshot reads and store destinations. Untaken branches must leave
        // their destinations unchanged, and a guest update invalidates the result.
        let firstChanged = -1;
        const flush = (end) => {
          if (firstChanged < 0) return;
          device.queue.writeBuffer(state, registerBytes + localAccesses[firstChanged],
            localWords, firstChanged * 4, (end - firstChanged) * 4);
          for (let i = firstChanged; i < end; i++) {
            const slot = localSlots[i];
            if (slot !== undefined) {
              for (let lane = 0; lane < 4; lane++) uploadedLocalWords[slot * 4 + lane] = localWords[i * 4 + lane];
              uploadedLocalSlots[slot] = 1;
            }
          }
          firstChanged = -1;
        };
        for (let i = 0; i < localAccesses.length; i++) {
          const address = localAccesses[i];
          const offset = i * 4;
          const slot = localSlots[i];
          const cached = slot * 4;
          let changed = slot === undefined || !uploadedLocalSlots[slot];
          for (let lane = 0; lane < 4; lane++) {
            const word = code.getUint32(address + lane * 4);
            localWords[offset + lane] = word;
            changed ||= word !== uploadedLocalWords[cached + lane];
          }
          if (!changed || (firstChanged >= 0 && address !== localAccesses[i - 1] + 16)) flush(i);
          if (changed && firstChanged < 0) firstChanged = i;
        }
        flush(localAccesses.length);
      }
      if (lastRegisterChange >= 0) {
        device.queue.writeBuffer(state, firstRegisterChange * 4, registers,
          firstRegisterChange, lastRegisterChange - firstRegisterChange + 1);
      }
      if (!entry.initializesCounters) {
        counters[0] = pc;
        device.queue.writeBuffer(state, entry.packedCounters ? transferBytes : countersOffset, counters);
      }
      const commands = device.createCommandEncoder();
      const pass = commands.beginComputePass();
      pass.setPipeline(compiled.pipeline);
      pass.setBindGroup(0, compiled.bindGroup);
      pass.dispatchWorkgroups(1);
      pass.end();
      if (entry.packedCounters) {
        commands.copyBufferToBuffer(state, 0, output, 0, resultBytes);
      } else {
        if (transferBytes) commands.copyBufferToBuffer(state, 0, output, 0, transferBytes);
        commands.copyBufferToBuffer(state, countersOffset, output, transferBytes, counterBytes);
        for (let i = 0; i < localWrites.length; i++) {
          const address = localWrites[i];
          commands.copyBufferToBuffer(state, registerBytes + address, output, storesOffset + i * 16, 16);
          // GPU stores change the device copy even if validation later fails.
          const slot = uploadSlots.get(address);
          if (slot !== undefined) uploadedLocalSlots[slot] = 0;
        }
      }
      device.queue.submit([commands.finish()]);
      await output.mapAsync(GPUMapMode.READ, 0, resultBytes);
      try {
        const result = new Uint32Array(output.getMappedRange(0, resultBytes));
        // Cache physical shader slots even when guest validation rejects the result.
        uploadedRegisters.set(result.subarray(0, transferWords));
        uploadedRegisterCount = transferWords;
        const [nextPc, status, , cycles] = result.subarray(transferWords);
        if ((nextPc & 0x3fffc) !== nextPc || status || cycles < (entry.minCycles ?? 1)
          || cycles > (entry.maxCycles ?? entry.inputWords.length) || !matches(entry)) return noDispatch;
        if (localWords && !localWords.every((value, index) => code.getUint32(localAccesses[index >>> 2] + (index & 3) * 4) === value)) return noDispatch;
        const destination = new Uint32Array(heap().buffer, gpr, registerWords);
        if (addressInputs) {
          for (const [lane, value] of addressInputs) {
            if (destination[lane] !== value) return noDispatch;
          }
        }
        if (localWrites.length) {
          const localStore = new Uint32Array(code.buffer, ls, 65536);
          const changes = [];
          for (let i = 0; i < localWrites.length; i++) {
            for (let word = 0; word < 4; word++) {
              const index = (localWrites[i] >>> 2) + word;
              const before = swapWord(localWords[storeSnapshotOffsets[i] + word]);
              const after = swapWord(result[(storesOffset >>> 2) + i * 4 + word]);
              if (before === after) continue;
              if (Atomics.compareExchange(localStore, index, before, after) !== before) {
                restoreStores({ localStore, changes });
                return noDispatch;
              }
              changes.push({ index, before, after });
            }
          }
          if (verifyExit && changes.length) pendingStores = { localStore, changes };
        }
        for (let lane = 0; lane < transferWords; lane++) destination[laneMap[lane]] = result[lane];
        if (!reportStats) return nextPc;
        return ((entry.maxCycles === undefined ? 0 : 0x80000000) | (cycles << 18) | nextPc) >>> 0;
      } finally {
        output.unmap();
      }
    } catch {
      uploadedRegisterCount = 0;
      return noDispatch;
    } finally {
      dispatchInProgress = false;
    }
  };
  dispatch.finish = (accepted) => {
    if (pendingStores && !accepted) restoreStores(pendingStores);
    pendingStores = undefined;
  };
  return dispatch;
}
