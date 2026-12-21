import { readFile } from "node:fs/promises";

const [framePath, storePath, phaseOption = "blend", rowOption, columnOption] = process.argv.slice(2);
const width = 1280;
const height = 720;
const localStoreBytes = 0x40000;
if (framePath === "--transpose-output") {
  const destinationWord = Number(phaseOption);
  if (!storePath || !Number.isInteger(destinationWord) || destinationWord < 0 ||
      destinationWord >= localStoreBytes || destinationWord % 4) {
    throw new Error("usage: locate-mlaa-capture-rows.mjs --transpose-output CAPTURE.ls DESTINATION_ADDRESS");
  }
  const [store, registers] = await Promise.all([readFile(storePath), readFile(`${storePath}.gpr`)]);
  if (store.length !== 2 * localStoreBytes || registers.length !== 4096) {
    throw new Error("expected paired SPU entry and return snapshots");
  }
  const reg = index => registers.readUInt32LE(index * 16 + 12);
  const [source, destination, size] = [reg(3), reg(4), reg(5)];
  const bytes = size * size * 4;
  const offset = destinationWord - destination;
  if ([source, destination].some(address => address % 4 || address + bytes > localStoreBytes) ||
      size === 0 || offset < 0 || offset >= bytes) {
    throw new Error("destination address is outside the captured transpose tile");
  }
  const x = (offset / 4) % size;
  const y = Math.floor(offset / 4 / size);
  const sourceWord = source + (x * size + y) * 4;
  const hex = word => `0x${word.toString(16).padStart(8, "0")}`;
  console.log(JSON.stringify({
    source: hex(source), destination: hex(destination), returnPc: hex(reg(0)),
    size, output: [x, y], sourceWord: hex(sourceWord), destinationWord: hex(destinationWord),
    input: hex(store.readUInt32BE(sourceWord)), outputWord: hex(store.readUInt32BE(destinationWord + localStoreBytes)),
    destinationBefore: hex(store.readUInt32BE(destinationWord)),
  }));
  process.exit(0);
}
if (framePath === "--pair-inputs") {
  if (!storePath || phaseOption === "blend") {
    throw new Error("usage: locate-mlaa-capture-rows.mjs --pair-inputs FIRST.ls SECOND.ls [COLUMNS]");
  }
  const columns = rowOption === undefined ? [] : rowOption.split(",").map(Number);
  if (columns.length > 16 || columns.some(column => !Number.isInteger(column) || column < 0 || column >= width)) {
    throw new RangeError("expected up to 16 columns inside the SDK strip");
  }
  const captures = await Promise.all([storePath, phaseOption].map(async path => {
    const [store, registers] = await Promise.all([readFile(path), readFile(path + ".gpr")]);
    if (store.length !== localStoreBytes * 2 || registers.length !== 4096) {
      throw new Error("expected a paired SDK local-store and register capture");
    }
    const reg = index => registers.readUInt32LE(index * 16 + 12);
    const rowWidth = reg(11) / 4;
    const rows = [3, 4, 5, 6].map(reg);
    const selector = reg(10) >>> 24;
    const count = reg(10) & 0xffffff;
    const candidates = reg(7);
    if (!Number.isInteger(rowWidth) || rowWidth < 4 || rowWidth > width || selector > 3 ||
      rows.some(address => address + rowWidth * 4 > localStoreBytes) ||
      candidates + count * 16 > localStoreBytes || columns.some(column => column >= rowWidth)) {
      throw new Error("invalid SDK pairing input layout");
    }
    return { store, rowWidth, rows, orientation: reg(9), selector, count, candidates };
  }));
  const [first, second] = captures;
  if (first.rowWidth !== second.rowWidth) throw new Error("pair captures must have the same strip width");
  const hex = word => word.toString(16).padStart(8, "0");
  const rows = first.rows.map((address, row) => {
    const terms = { changed: 0, edgeFlags: 0, distance: 0, positions: [] };
    for (let column = 0; column < first.rowWidth; column++) {
      const a = first.store.readUInt32BE(address + column * 4);
      const b = second.store.readUInt32BE(second.rows[row] + column * 4);
      terms.changed += Number(a !== b);
      terms.edgeFlags += Number(((a ^ b) & 0xc0000000) !== 0);
      terms.distance += Number(((a ^ b) & 0xffff) !== 0);
      if (columns.includes(column)) terms.positions.push([column, hex(a), hex(b)]);
    }
    return terms;
  });
  let matchingCandidates = 0;
  for (let index = 0; index < Math.min(first.count, second.count); index++) {
    const [a, b] = captures.map(({ store, candidates, selector }) => store.readUInt32BE(candidates + index * 16 + selector * 4));
    if (a === b) matchingCandidates++;
  }
  console.log(JSON.stringify({
    width: first.rowWidth,
    owners: captures.map(({ rows, orientation, selector, count }) => ({ rows: rows.map(hex), orientation, selector, count })),
    matchingCandidates,
    rows,
  }));
  process.exit(0);
}
if (framePath === "--dma-watch") {
  const address = Number(phaseOption);
  if (!storePath || !Number.isInteger(address) || address <= 0 || address > 0xfffffffc || address % 4) {
    throw new Error("usage: locate-mlaa-capture-rows.mjs --dma-watch LOG WATCHED_ADDRESS");
  }
  const log = await readFile(storePath, "utf8");
  const pattern = /SPU DMA memory watch: access=(\d+) direction=(GET|PUT) thread=(0x[0-9a-f]+) pc=(0x[0-9a-f]+) ea=0x[0-9a-f]+ ls=0x[0-9a-f]+ size=(0x[0-9a-f]+) watch=(0x[0-9a-f]+) word=(0x[0-9a-f]+) lr=(0x[0-9a-f]+)/gi;
  const transfers = Array.from(log.matchAll(pattern), ([, index, direction, thread, pc, size, watch, word, lr]) => ({
    index: Number(index), direction, thread, pc, size: Number(size), watch: Number(watch), word, lr,
  })).filter(transfer => transfer.watch === address && transfer.size === width * 4);
  transfers.sort((a, b) => a.index - b.index);
  const patterns = new Map();
  let reads = [];
  for (const transfer of transfers) {
    if (transfer.direction === "GET") {
      reads.push(transfer);
      continue;
    }
    const record = { word: transfer.word, writer: transfer.pc, readers: reads.map(({ lr, thread }) =>
      ({ lr, writerThread: thread === transfer.thread })) };
    const key = JSON.stringify(record);
    if (!patterns.has(key)) patterns.set(key, { ...record, writes: 0 });
    patterns.get(key).writes++;
    reads = [];
  }
  console.log(JSON.stringify([...patterns.values()].sort((a, b) => b.writes - a.writes)));
  process.exit(0);
}
if (framePath === "--dma-range") {
  const base = Number(process.argv[4]);
  if (!storePath || !Number.isInteger(base) || base <= 0 || base > 0xffffffff) {
    throw new Error("usage: locate-mlaa-capture-rows.mjs --dma-range LOG FRAMEBUFFER_ADDRESS");
  }
  const log = await readFile(storePath, "utf8");
  const pattern = /SPU DMA range: index=(\d+) direction=(GET|PUT) thread=(0x[0-9a-f]+) pc=(0x[0-9a-f]+) lr=(0x[0-9a-f]+) ea=(0x[0-9a-f]+) ls=(0x[0-9a-f]+) size=(0x[0-9a-f]+)/g;
  const transfers = Array.from(log.matchAll(pattern), ([, index, direction, thread, pc, lr, ea, ls, size]) => ({
    index: Number(index), direction, thread, pc, lr, ls,
    row: (Number(ea) - base) / (width * 4),
    bytes: Number(size),
  })).filter(transfer => Number.isInteger(transfer.row) && transfer.row >= 0 && transfer.row < height);
  transfers.sort((a, b) => a.index - b.index);
  for (const transfer of transfers) console.log(JSON.stringify(transfer));
  process.exit(0);
}
if (!framePath || !storePath || !["blend", "edge", "runs", "shape", "pair"].includes(phaseOption)) {
  throw new Error("usage: locate-mlaa-capture-rows.mjs PAIRED_FRAME.bgra PAIRED_CALL.ls [blend|edge|runs|shape|pair] [first-horizontal-run-row|red|--compaction[=BASE:CAPACITY:ROW_A:ROW_B] [COLUMN]|--selector[=PC]|--width=PIXELS [COLUMN|spans]]");
}
const [frame, localStore, registers] = await Promise.all([framePath, storePath, storePath + ".gpr"].map(path => readFile(path)));
if (frame.length !== width * height * 8 || localStore.length !== localStoreBytes * 2 || registers.length !== 4096) {
  throw new Error("expected paired 1280×720 BGRA frames and an SPU call capture");
}
const rows = new Set();
const reg = index => registers.readUInt32LE(index * 16 + 12);
const explicitCompaction = rowOption?.startsWith("--compaction=");
if (phaseOption === "shape" && (rowOption === "--compaction" || explicitCompaction)) {
  const [base, capacity, rowA, rowB] = explicitCompaction
    ? rowOption.slice("--compaction=".length).split(":").map(Number)
    : [3, 7, 5, 6].map(reg);
  const counts = explicitCompaction ? undefined : [registers.readUInt32LE(2048 + 60), registers.readUInt32LE(2048 + 56)];
  const before = localStore.subarray(0, localStoreBytes);
  const after = localStore.subarray(localStoreBytes);
  if (![base, capacity, rowA, rowB].every(value => Number.isInteger(value) && value >= 0) ||
    capacity < 1 || base + capacity * 32 > localStoreBytes ||
    Math.max(rowA, rowB) + capacity * 4 > localStoreBytes || counts?.some(spanCount => spanCount > capacity)) {
    throw new Error("compaction records exceed the captured local store");
  }
  const hex = word => word.toString(16).padStart(8, "0");
  console.log(JSON.stringify({ returnPc: hex(reg(0)), base: hex(base), count: explicitCompaction ? undefined : reg(4),
    rowA: hex(rowA), rowB: hex(rowB), capacity, counts }));
  if (columnOption !== undefined || explicitCompaction) {
    const column = Number(columnOption);
    if (!Number.isInteger(column) || column < 0 || column >= capacity) {
      throw new RangeError("expected a column within the compaction row");
    }
    const rows = [rowA, rowB].map(address => {
      const pixelAddress = address + column * 4;
      return { address: hex(pixelAddress), before: hex(before.readUInt32BE(pixelAddress)), after: hex(after.readUInt32BE(pixelAddress)) };
    });
    const spans = [];
    for (const [list, spanCount] of (counts ?? [capacity, capacity]).entries()) {
      for (let index = 0; index < spanCount; index++) {
        const address = base + (capacity - 1 - index) * 32 + list * 16;
        const pointers = [after.readUInt32BE(address + 8), after.readUInt32BE(address + 12)];
        if (explicitCompaction && (!pointers.includes(rowA) || !pointers.includes(rowB) ||
          before.subarray(address, address + 16).equals(after.subarray(address, address + 16)))) continue;
        const first = after.readUInt16BE(address) / 4;
        const last = after.readUInt16BE(address + 2) / 4;
        if (first <= column && column <= last) {
          spans.push({ list, index, first, last, address: hex(address),
            weights: [after.readUInt16BE(address + 4), after.readUInt16BE(address + 6)], pointers: pointers.map(hex) });
        }
      }
    }
    const inputPairs = explicitCompaction ? undefined : Array.from({ length: Math.min(reg(4), capacity, 8) }, (_, index) =>
      Array.from({ length: 4 }, (_, word) => hex(before.readUInt32BE(base + index * 16 + word * 4))));
    console.log(JSON.stringify({ column, rows, spanSource: explicitCompaction ? "changed-records" : "returned-lists", spans, inputPairs }));
    process.exit(0);
  }
  for (let slot = 0; slot < Math.min(capacity, 8); slot++) {
    const address = base + (capacity - 1 - slot) * 32;
    const words = Array.from({ length: 8 }, (_, index) => hex(after.readUInt32BE(address + index * 4)));
    console.log(JSON.stringify({ slot, address: hex(address), words }));
  }
  const changedWords = [];
  for (let address = 0; address < localStoreBytes; address += 4) {
    if (before.readUInt32BE(address) !== after.readUInt32BE(address)) changedWords.push(address);
  }
  console.log(JSON.stringify({ changedWords: changedWords.length, first: hex(changedWords[0] ?? 0), last: hex(changedWords.at(-1) ?? 0) }));
  process.exit(0);
}
const blendWidth = phaseOption === "blend" && rowOption?.startsWith("--width=") ? Number(rowOption.slice(8)) : undefined;
const rowWidth = phaseOption === "runs" ? reg(15) : phaseOption === "edge" ? reg(8) : phaseOption === "pair" ? reg(11) / 4 : blendWidth ?? 720;
if (rowWidth < 1 || rowWidth > width) throw new Error("captured strip width is out of range");
if (columnOption !== undefined) {
  const listSpans = columnOption === "spans";
  const listRows = columnOption.startsWith("pixel=");
  const column = Number(listRows ? columnOption.slice(6) : columnOption);
  if (phaseOption !== "blend" || (!listSpans && (!Number.isInteger(column) || column < 0 || column >= rowWidth))) {
    throw new RangeError("expected a blend column within the captured strip or spans");
  }
  const descriptors = [];
  for (let i = 0; i < reg(4); i++) {
    const descriptor = reg(3) - i * 32;
    const first = localStore.readUInt16BE(descriptor) / 4;
    const last = localStore.readUInt16BE(descriptor + 2) / 4;
    if (!listSpans && !listRows && (column < first || column > last)) continue;
    const rows = [8, 12].map(offset => {
      const pointer = localStore.readUInt32BE(descriptor + offset);
      if (listSpans) return `0x${pointer.toString(16)}`;
      const color = localStore.readUInt32BE(pointer + column * 4);
      return {
        offset: offset - i * 32,
        pointer: pointer.toString(16),
        before: color.toString(16).padStart(8, "0"),
        after: localStore.readUInt32BE(localStoreBytes + pointer + column * 4).toString(16).padStart(8, "0"),
        filter: `3:${offset - i * 32}:0x${(color & 0xffffff).toString(16)}:0xffffff:${column * 4}`,
      };
    });
    descriptors.push({
      index: i,
      first,
      last,
      firstWeight: localStore.readUInt16BE(descriptor + 4),
      lastWeight: localStore.readUInt16BE(descriptor + 6),
      rows,
    });
  }
  if (listRows) {
    const pixels = new Map();
    for (const { first, last, rows } of descriptors) {
      for (const { pointer, before, after } of rows) {
        if (!pixels.has(pointer)) pixels.set(pointer, { pointer, before, after, coveringSpans: 0 });
        if (first <= column && column <= last) pixels.get(pointer).coveringSpans++;
      }
    }
    console.log(JSON.stringify([...pixels.values()]));
  } else {
    console.log(JSON.stringify(descriptors));
  }
  process.exit(0);
}
if (phaseOption === "blend") {
  for (let i = 0; i < reg(4); i++) {
    rows.add(localStore.readUInt32BE(reg(3) - i * 32 + 8));
    rows.add(localStore.readUInt32BE(reg(3) - i * 32 + 12));
  }
} else {
  for (let i = 3; i <= (phaseOption === "edge" || phaseOption === "shape" ? 7 : 6); i++) rows.add(reg(i));
}
const rgb = 0xffffff;
const edge = (a, b) => {
  const threshold = Math.min(a >>> 24, b >>> 24);
  return [0, 8, 16].some(shift => Math.abs(((a >>> shift) & 255) - ((b >>> shift) & 255)) >= threshold);
};
const pixels = new Uint32Array(frame.buffer, frame.byteOffset, frame.length / 4);
if (phaseOption === "runs") console.log(JSON.stringify({ rowWidth, edgeMask: reg(16).toString(16) }));
if ((phaseOption === "pair" && rowOption === "--selector") || rowOption?.startsWith("--selector=")) {
  const entry = rowOption === "--selector" ? 0x8610 : Number(rowOption.slice(11));
  if (!Number.isInteger(entry) || entry < 0 || entry >= localStoreBytes || entry % 4) {
    throw new RangeError("expected an aligned SPU call address");
  }
  const hex = value => `0x${value.toString(16)}`;
  console.log(JSON.stringify({
    RPCS3_WATCH_SPU_LS: hex(entry),
    RPCS3_CAPTURE_SPU_DMA_OPCODE: hex(localStore.readUInt32BE(entry)),
    RPCS3_CAPTURE_SPU_CALL_GPR: rowOption === "--selector" ? `10:${reg(10) & 0xffffff}:0xffffff,11:${reg(11)}` : undefined,
    rowWidth,
  }));
  process.exit(0);
}
if (rowOption !== undefined && rowOption !== "red" && blendWidth === undefined) {
  const firstRow = Number(rowOption);
  if (phaseOption !== "runs" || rowWidth !== width || !Number.isInteger(firstRow) || firstRow < 0 || firstRow + 4 >= height) {
    throw new RangeError("expected the first of four horizontal run rows");
  }
  const withThreshold = color => {
    const peak = Math.max(color & 255, (color >>> 8) & 255, (color >>> 16) & 255);
    return (color & rgb) | (Math.max(10, (peak * 89) >> 8) << 24);
  };
  for (const [rowIndex, address] of [...rows].entries()) {
    const y = firstRow + rowIndex;
    const counts = { captured: 0, alongMissing: 0, alongExtra: 0, acrossMissing: 0, acrossExtra: 0, rgbDifferences: 0 };
    for (let x = 0; x < width - 1; x++) {
      const input = pixels[y * width + x];
      const neighbor = pixels[y * width + x + 1];
      const guest = localStore.readUInt32BE(address + x * 4);
      const expected = Boolean(guest & reg(16));
      const predicted = edge(withThreshold(input), withThreshold(neighbor));
      const across = edge(withThreshold(input), withThreshold(pixels[(y + 1) * width + x]));
      counts.captured += Number(expected);
      counts.alongMissing += Number(expected && !predicted);
      counts.alongExtra += Number(!expected && predicted);
      counts.acrossMissing += Number(expected && !across);
      counts.acrossExtra += Number(!expected && across);
      counts.rgbDifferences += Number(((input ^ guest) & rgb) !== 0);
    }
    console.log(JSON.stringify({ y, ...counts }));
  }
  process.exit(0);
}
for (const [rowIndex, row] of [...rows].entries()) {
  for (const [phase, name] of ["before", "after"].entries()) {
    const address = phaseOption === "runs" && phase === 1 ? reg(11 + rowIndex) : row;
    if (address + rowWidth * 4 > localStoreBytes) throw new Error("captured row exceeds SPU local store");
    // Horizontal pairing supplies a classified color row followed by packed
    // run-distance rows that retain only the red channel in the RGB field.
    const colorMask = rowOption === "red" || (phaseOption === "pair" && rowWidth === 1280 && rowIndex > 0) ? 0xff0000 : rgb;
    const source = Uint32Array.from({ length: rowWidth }, (_, x) => localStore.readUInt32BE(phase * localStoreBytes + address + x * 4) & colorMask);
    const framePhase = phaseOption === "blend" ? phase : 0;
    const target = pixels.subarray(framePhase * width * height, (framePhase + 1) * width * height);
    const samples = Array.from({ length: Math.min(rowWidth, 32) }, (_, sample) =>
      Math.min(rowWidth - 1, Math.floor((sample + 0.5) * rowWidth / 32)));
    const best = [];
    for (const [axis, xStep, yStep] of [["horizontal", 1, 0], ["vertical", 0, 1]]) {
      for (const flipped of [false, true]) {
        const stride = (xStep + yStep * width) * (flipped ? -1 : 1);
        const origin = flipped ? (rowWidth - 1) * -stride : 0;
        for (let y = 0; y + (rowWidth - 1) * yStep < height; y++) {
          for (let x = 0; x + (rowWidth - 1) * xStep < width; x++) {
            const start = y * width + x + origin;
            let score = 0;
            for (const sample of samples) score += Number(source[sample] === (target[start + sample * stride] & colorMask));
            if (best.length >= 4 && score < best.at(-1).score) continue;
            let matches = 0;
            for (let i = 0; i < rowWidth; i++) matches += Number(source[i] === (target[start + i * stride] & colorMask));
            best.push({ axis, x, y, flipped, score, matches });
            best.sort((a, b) => b.score - a.score || b.matches - a.matches);
            if (best.length > 4) best.pop();
          }
        }
      }
    }
    console.log(JSON.stringify({ row: address.toString(16), phase: name, matches: best }));
    if (rowOption === "red" && phaseOption === "pair" && phase === 0) {
      const { x, y, axis, flipped } = best[0];
      const stride = axis === "vertical" ? width : 1;
      const start = y * width + x;
      const differences = [];
      for (let i = 0; i < rowWidth && differences.length < 8; i++) {
        const frameIndex = start + (flipped ? rowWidth - 1 - i : i) * stride;
        const inputChannel = target[frameIndex] & colorMask;
        if (source[i] !== inputChannel) differences.push([i, source[i] >>> 16, inputChannel >>> 16,
          (pixels[width * height + frameIndex] & colorMask) >>> 16]);
      }
      console.log(JSON.stringify({ row: address.toString(16), redDifferences: differences }));
    }
    if (phaseOption === "edge" && phase === 0) {
      let differences = 0;
      const examples = new Map();
      for (let i = 0; i < rowWidth; i++) {
        const color = localStore.readUInt32BE(address + i * 4);
        const peak = Math.max(color & 255, (color >>> 8) & 255, (color >>> 16) & 255);
        const guest = color >>> 24;
        const predicted = Math.max(10, (peak * 89) >> 8);
        if (guest !== predicted) {
          differences++;
          if (examples.size < 6) examples.set(peak, { peak, guest, predicted });
        }
      }
      console.log(JSON.stringify({ thresholdDifferences: differences, samples: rowWidth, examples: [...examples.values()] }));
      if (rowIndex < 4) {
        const nextRow = reg(4 + rowIndex);
        const flagDifferences = [0, 0];
        const tailChanges = [0, 0];
        for (let i = 0; i < rowWidth; i++) {
          const input = localStore.readUInt32BE(address + i * 4);
          const actual = localStore.readUInt32BE(localStoreBytes + address + i * 4);
          if (i >= rowWidth - 4) {
            tailChanges[0] += Number(((input ^ actual) & 0x40000000) !== 0);
            tailChanges[1] += Number(((input ^ actual) & 0x80000000) !== 0);
            continue;
          }
          const nextInScan = localStore.readUInt32BE(address + (i + 1) * 4);
          const nextAcrossScan = localStore.readUInt32BE(nextRow + i * 4);
          flagDifferences[0] += Number(edge(input, nextInScan) !== Boolean(actual & 0x40000000));
          flagDifferences[1] += Number(edge(input, nextAcrossScan) !== Boolean(actual & 0x80000000));
        }
        console.log(JSON.stringify({ flagDifferences, tailChanges, compared: rowWidth - 4 }));
      }
    }
  }
}
