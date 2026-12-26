import test from "node:test";
import assert from "node:assert/strict";
import {
  MemoryChunkStore,
  HttpRangeBlockStorageProvider,
  EmulatorJsStorageAdapter,
} from "../public/rpcs3-storage-provider.mjs";

function makeMockFetch(data, etag = '"v1"') {
  let requests = 0;
  const fetchImpl = async (url, init = {}) => {
    requests++;
    if (init.method === "HEAD") {
      return {
        ok: true,
        status: 200,
        headers: new Map([
          ["content-length", String(data.byteLength)],
          ["etag", etag],
          ["accept-ranges", "bytes"],
        ]),
      };
    }
    const range = init.headers?.Range || "";
    const match = /^bytes=(\d+)-(\d+)$/.exec(range);
    assert.ok(match, `expected Range header, got ${range}`);
    const start = Number(match[1]);
    const end = Number(match[2]);
    const slice = data.subarray(start, end + 1);
    return {
      ok: true,
      status: 206,
      headers: new Map([["content-range", `bytes ${start}-${end}/${data.byteLength}`]]),
      arrayBuffer: async () => slice.buffer.slice(slice.byteOffset, slice.byteOffset + slice.byteLength),
    };
  };
  return { fetchImpl, getRequests: () => requests };
}

test("HttpRangeBlockStorageProvider aligns reads, spans chunks, caches nearside, and deduplicates", async () => {
  const iso = new Uint8Array(256);
  for (let i = 0; i < iso.length; i++) iso[i] = i & 0xff;
  const { fetchImpl, getRequests } = makeMockFetch(iso, '"iso-etag-1"');
  const store = new MemoryChunkStore();
  const provider = new HttpRangeBlockStorageProvider({
    blockSize: 64,
    maxCacheBytes: 128,
    fetch: fetchImpl,
    chunkStore: store,
  });

  // Cross-block read [50..80) should fetch blocks 0 and 1 (1 HEAD + 2 GETs = 3 requests)
  const a = await provider.readRange("https://cdn.example/game.iso", 50, 30);
  assert.equal(a.byteLength, 30);
  assert.deepEqual([...a], Array.from({ length: 30 }, (_, i) => 50 + i));
  assert.equal(getRequests(), 3);

  // Repeat read inside blocks 0..1 must be 100% cache hit (still 3 total requests)
  const b = await provider.readRange("https://cdn.example/game.iso", 60, 10);
  assert.deepEqual([...b], Array.from({ length: 10 }, (_, i) => 60 + i));
  assert.equal(getRequests(), 3);
  assert.equal(provider.getStats().hits, 2);

  // Reading block 2 evicts LRU block 0 under 128-byte cap
  const c = await provider.readRange("https://cdn.example/game.iso", 130, 16);
  assert.deepEqual([...c], Array.from({ length: 16 }, (_, i) => 130 + i));
  assert.equal(store.totalBytes, 128);
});

test("EmulatorJsStorageAdapter delegates range reads and save persistence to host", async () => {
  const rom = new Uint8Array([10, 20, 30, 40, 50]);
  const saves = new Map();
  const adapter = new EmulatorJsStorageAdapter({
    getGameData: async () => rom,
    loadSave: async (k) => saves.get(k) ?? null,
    saveData: async (k, v) => saves.set(k, v),
  });

  const meta = await adapter.stat("BLUS30359");
  assert.equal(meta.size, 5);
  const chunk = await adapter.readRange("BLUS30359", 1, 3);
  assert.deepEqual([...chunk], [20, 30, 40]);

  assert.equal(await adapter.readSave("slot0"), null);
  await adapter.writeSave("slot0", new Uint8Array([1, 2, 3]));
  assert.deepEqual([...(await adapter.readSave("slot0"))], [1, 2, 3]);
});
