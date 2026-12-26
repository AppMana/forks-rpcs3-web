// Pluggable storage, HTTP Range streaming, nearside OPFS block cache, and EmulatorJS adapter
// for RPCS3-Web. Designed with zero framework dependencies so host frontends (including
// EmulatorJS) can supply their own fetching, caching, and save-data persistence backends.

export const DEFAULT_BLOCK_SIZE = 2 * 1024 * 1024; // 2 MiB aligned chunks
export const DEFAULT_MAX_CACHE_BYTES = 1024 * 1024 * 1024; // 1 GiB nearside LRU cap

/**
 * Abstract contract implemented by all pluggable storage backends:
 *   - stat(id): Promise<{ size: number, etag: string, acceptRanges: boolean }>
 *   - readRange(id, offset, length): Promise<Uint8Array>
 *   - readSave(key): Promise<Uint8Array | null>
 *   - writeSave(key, bytes): Promise<void>
 *   - getStats(): { hits: number, misses: number, bytesFetched: number, bytesCached: number }
 */

/**
 * In-memory block store backing (used for unit tests or ephemeral environments without OPFS).
 */
export class MemoryChunkStore {
  constructor() {
    this.map = new Map();
    this.lru = [];
    this.totalBytes = 0;
  }

  async get(key) {
    const entry = this.map.get(key);
    if (!entry) return null;
    this.#touch(key);
    return entry;
  }

  async put(key, bytes, maxBytes = DEFAULT_MAX_CACHE_BYTES) {
    const copy = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const existing = this.map.get(key);
    if (existing) {
      this.totalBytes -= existing.byteLength;
    }
    this.map.set(key, copy);
    this.totalBytes += copy.byteLength;
    this.#touch(key);
    while (this.totalBytes > maxBytes && this.lru.length > 1) {
      const oldest = this.lru.shift();
      const removed = this.map.get(oldest);
      if (removed) {
        this.totalBytes -= removed.byteLength;
        this.map.delete(oldest);
      }
    }
  }

  async deletePrefix(prefix) {
    for (const key of [...this.map.keys()]) {
      if (key.startsWith(prefix)) {
        const removed = this.map.get(key);
        this.totalBytes -= removed ? removed.byteLength : 0;
        this.map.delete(key);
      }
    }
    this.lru = this.lru.filter((k) => !k.startsWith(prefix));
  }

  #touch(key) {
    const idx = this.lru.indexOf(key);
    if (idx >= 0) this.lru.splice(idx, 1);
    this.lru.push(key);
  }
}

/**
 * OPFS-backed nearside chunk store (`opfs://rpcs3-block-cache/<namespace>/<chunk>.bin`)
 * with LRU eviction persisted across sessions.
 */
export class OpfsChunkStore {
  constructor(rootDirName = "rpcs3-block-cache") {
    this.rootDirName = rootDirName;
    this.lru = [];
    this.sizes = new Map();
    this.totalBytes = 0;
    this._dirPromise = null;
  }

  async #dir() {
    if (!this._dirPromise) {
      this._dirPromise = (async () => {
        const root = await navigator.storage.getDirectory();
        return root.getDirectoryHandle(this.rootDirName, { create: true });
      })();
    }
    return this._dirPromise;
  }

  #safeName(key) {
    return key.replace(/[^a-zA-Z0-9._-]/g, "_");
  }

  async get(key) {
    const dir = await this.#dir();
    const name = this.#safeName(key);
    try {
      const fh = await dir.getFileHandle(name);
      const file = await fh.getFile();
      const buf = new Uint8Array(await file.arrayBuffer());
      this.#touch(name, buf.byteLength);
      return buf;
    } catch {
      return null;
    }
  }

  async put(key, bytes, maxBytes = DEFAULT_MAX_CACHE_BYTES) {
    const dir = await this.#dir();
    const name = this.#safeName(key);
    const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const fh = await dir.getFileHandle(name, { create: true });
    const writable = await fh.createWritable();
    await writable.write(data);
    await writable.close();
    this.#touch(name, data.byteLength);
    while (this.totalBytes > maxBytes && this.lru.length > 1) {
      const oldest = this.lru.shift();
      const oldSize = this.sizes.get(oldest) ?? 0;
      this.sizes.delete(oldest);
      this.totalBytes = Math.max(0, this.totalBytes - oldSize);
      try {
        await dir.removeEntry(oldest);
      } catch {
        // Ignore already-evicted entries
      }
    }
  }

  async deletePrefix(prefix) {
    const dir = await this.#dir();
    const safePrefix = this.#safeName(prefix);
    for await (const [name] of dir.entries()) {
      if (name.startsWith(safePrefix)) {
        const oldSize = this.sizes.get(name) ?? 0;
        this.sizes.delete(name);
        this.totalBytes = Math.max(0, this.totalBytes - oldSize);
        await dir.removeEntry(name).catch(() => {});
      }
    }
    this.lru = this.lru.filter((k) => !k.startsWith(safePrefix));
  }

  #touch(name, byteLength) {
    const prev = this.sizes.get(name) ?? 0;
    this.totalBytes += byteLength - prev;
    this.sizes.set(name, byteLength);
    const idx = this.lru.indexOf(name);
    if (idx >= 0) this.lru.splice(idx, 1);
    this.lru.push(name);
  }
}

/**
 * HTTP Range streaming ISO provider backed by a nearside chunk store (OPFS by default).
 * Only fetches the aligned blocks the PS3 actually reads, deduplicates concurrent requests
 * for the same block, and invalidates stale blocks automatically when the server ETag changes.
 */
export class HttpRangeBlockStorageProvider {
  constructor(options = {}) {
    this.blockSize = options.blockSize ?? DEFAULT_BLOCK_SIZE;
    this.maxCacheBytes = options.maxCacheBytes ?? DEFAULT_MAX_CACHE_BYTES;
    this.fetchImpl = options.fetch ?? globalThis.fetch.bind(globalThis);
    this.chunkStore = options.chunkStore ?? new OpfsChunkStore();
    this.saveStore = options.saveStore ?? new MemoryChunkStore();
    this.headers = options.headers ?? {};
    this._meta = new Map();
    this._inflight = new Map();
    this._stats = { hits: 0, misses: 0, bytesFetched: 0, bytesCached: 0 };
  }

  async stat(url) {
    if (this._meta.has(url)) return this._meta.get(url);
    const response = await this.fetchImpl(url, { method: "HEAD", headers: this.headers });
    if (!response.ok) {
      throw new Error(`HEAD ${url} failed with HTTP ${response.status}`);
    }
    const size = Number(response.headers.get("content-length") || 0);
    const etag = (response.headers.get("etag") || response.headers.get("last-modified") || `size-${size}`).replace(/"/g, "");
    const acceptRanges = (response.headers.get("accept-ranges") || "").toLowerCase() !== "none";
    const meta = { size, etag, acceptRanges };
    this._meta.set(url, meta);
    return meta;
  }

  async readRange(url, offset, length) {
    if (length <= 0) return new Uint8Array(0);
    const meta = await this.stat(url);
    if (offset >= meta.size) return new Uint8Array(0);
    const clampedLength = Math.min(length, meta.size - offset);
    const out = new Uint8Array(clampedLength);

    const firstBlock = Math.floor(offset / this.blockSize);
    const lastBlock = Math.floor((offset + clampedLength - 1) / this.blockSize);

    const blocks = await Promise.all(
      Array.from({ length: lastBlock - firstBlock + 1 }, (_, i) => this.#getBlock(url, meta, firstBlock + i))
    );

    let written = 0;
    for (let i = 0; i < blocks.length; i++) {
      const blockIndex = firstBlock + i;
      const blockStart = blockIndex * this.blockSize;
      const sliceStart = Math.max(0, offset - blockStart);
      const sliceEnd = Math.min(blocks[i].byteLength, offset + clampedLength - blockStart);
      const chunk = blocks[i].subarray(sliceStart, sliceEnd);
      out.set(chunk, written);
      written += chunk.byteLength;
    }
    return out;
  }

  async prefetchBlocks(url, startOffset, byteCount) {
    const meta = await this.stat(url);
    const firstBlock = Math.floor(startOffset / this.blockSize);
    const lastBlock = Math.floor((Math.min(meta.size, startOffset + byteCount) - 1) / this.blockSize);
    for (let b = firstBlock; b <= lastBlock; b++) {
      await this.#getBlock(url, meta, b);
    }
  }

  async readSave(key) {
    return this.saveStore.get(`save:${key}`);
  }

  async writeSave(key, bytes) {
    await this.saveStore.put(`save:${key}`, bytes, this.maxCacheBytes);
  }

  getStats() {
    return {
      ...this._stats,
      bytesCached: this.chunkStore.totalBytes ?? 0,
      hitRate: this._stats.hits + this._stats.misses > 0
        ? this._stats.hits / (this._stats.hits + this._stats.misses)
        : 0,
    };
  }

  async #getBlock(url, meta, blockIndex) {
    const cacheKey = `${meta.etag}:${blockIndex}`;
    const cached = await this.chunkStore.get(cacheKey);
    if (cached) {
      this._stats.hits++;
      return cached;
    }
    if (this._inflight.has(cacheKey)) {
      return this._inflight.get(cacheKey);
    }
    const promise = (async () => {
      const start = blockIndex * this.blockSize;
      const end = Math.min(meta.size - 1, start + this.blockSize - 1);
      const response = await this.fetchImpl(url, {
        method: "GET",
        headers: { ...this.headers, Range: `bytes=${start}-${end}` },
      });
      if (response.status !== 206 && response.status !== 200) {
        throw new Error(`Range GET ${url} [${start}-${end}] failed with HTTP ${response.status}`);
      }
      const bytes = new Uint8Array(await response.arrayBuffer());
      this._stats.misses++;
      this._stats.bytesFetched += bytes.byteLength;
      await this.chunkStore.put(cacheKey, bytes, this.maxCacheBytes);
      return bytes;
    })();
    this._inflight.set(cacheKey, promise);
    try {
      return await promise;
    } finally {
      this._inflight.delete(cacheKey);
    }
  }
}

/**
 * Adapter that lets EmulatorJS supply its own caching, ROM fetching, and save-state/SRAM
 * persistence so RPCS3-Web can be lifted directly as an EmulatorJS core.
 */
export class EmulatorJsStorageAdapter {
  constructor(ejsHost) {
    if (!ejsHost) throw new TypeError("EmulatorJsStorageAdapter requires an EmulatorJS host object");
    this.host = ejsHost;
    this._stats = { hits: 0, misses: 0, bytesFetched: 0, bytesCached: 0 };
  }

  async stat(gameId) {
    if (typeof this.host.statGame === "function") return this.host.statGame(gameId);
    const data = await this.host.getGameData(gameId);
    return { size: data.byteLength, etag: String(gameId), acceptRanges: true };
  }

  async readRange(gameId, offset, length) {
    if (typeof this.host.readGameRange === "function") {
      const bytes = await this.host.readGameRange(gameId, offset, length);
      this._stats.hits++;
      return bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    }
    const full = await this.host.getGameData(gameId);
    const view = full instanceof Uint8Array ? full : new Uint8Array(full);
    this._stats.hits++;
    return view.subarray(offset, Math.min(view.byteLength, offset + length));
  }

  async readSave(key) {
    if (typeof this.host.loadSave === "function") {
      const data = await this.host.loadSave(key);
      return data ? (data instanceof Uint8Array ? data : new Uint8Array(data)) : null;
    }
    return null;
  }

  async writeSave(key, bytes) {
    if (typeof this.host.saveData === "function") {
      await this.host.saveData(key, bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes));
    }
  }

  getStats() {
    return { ...this._stats };
  }
}
