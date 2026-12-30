/* SPDX-License-Identifier: AGPL-3.0-or-later */
// The bytes of the ffmpeg core (ffmpeg-core.wasm, 32 MB). A device's SD release leaves this one file out, so it is
// looked for in three places: this browser's own cache, the device, then the public CDN it was vendored from.
// Whatever the place, only the exact vendored build is accepted (size + SHA-256): it runs next to the glue
// (ffmpeg-core.js) shipped with the app. Everything outside is injected, so tests/video-studio-engine.test.mjs
// runs it in Node.

export const CORE = {
  file: 'ffmpeg-core.wasm',
  bytes: 32129114,
  sha256: '2390efa7fb66e7e42dbae15427571a5ffc96b829480904c30f471f0a78967f61',
  cdn: 'https://cdn.jsdelivr.net/npm/@ffmpeg/core@0.12.6/dist/umd/ffmpeg-core.wasm',
};

// Read a response into one buffer of the expected size, reporting 0..1. null = not the file we want.
async function readExact(r, size, onProgress) {
  if (!r.ok) { if (r.body && r.body.cancel) r.body.cancel().catch(() => {}); return null; }
  if (!r.body || !r.body.getReader) {
    const b = new Uint8Array(await r.arrayBuffer());
    return b.length === size ? b : null;
  }
  const out = new Uint8Array(size), rd = r.body.getReader();
  let n = 0;
  for (;;) {
    const { done, value } = await rd.read();
    if (done) break;
    if (n + value.length > size) { rd.cancel().catch(() => {}); return null; }
    out.set(value, n); n += value.length;
    onProgress(n / size);
  }
  return n === size ? out : null;
}

// → Uint8Array. Throws { code: 'engine_unavailable' } when no place has it.
//   localUrl    where the device would serve it
//   cache       { get(key), put(key, bytes) }: a miss or a failure is null, never an exception
//   lock(fn)    the OS-wide download gate: a device serves one large file at a time
//   onProgress(source, 0..1)   source: 'device' | 'internet'
export async function coreBytes({ localUrl, fetch, sha256Hex, cache, lock = (fn) => fn(), onProgress = () => {}, core = CORE }) {
  const good = (b) => !!b && b.length === core.bytes && sha256Hex(b) === core.sha256;

  const kept = await cache.get(core.sha256);
  if (good(kept)) return kept;

  const from = async (source, url, opts) => {
    try { return await readExact(await fetch(url, opts), core.bytes, (p) => onProgress(source, p)); } catch { return null; }
  };
  let b = await lock(() => from('device', localUrl));
  if (!good(b)) b = await from('internet', core.cdn, { credentials: 'omit', referrerPolicy: 'no-referrer' });
  if (!good(b)) throw Object.assign(new Error('engine_unavailable'), { code: 'engine_unavailable' });
  await cache.put(core.sha256, b);
  return b;
}

// IndexedDB, not the Cache API: a device on the LAN is plain http, where the Cache API does not exist.
export function browserCache(name = 'video-studio-engine') {
  const STORE = 'files';
  const run = (mode, op) => new Promise((res) => {
    let rq;
    try { rq = indexedDB.open(name, 1); } catch { res(null); return; }
    rq.onupgradeneeded = () => rq.result.createObjectStore(STORE);
    rq.onerror = rq.onblocked = () => res(null);
    rq.onsuccess = () => {
      const db = rq.result, end = (v) => { db.close(); res(v); };
      try {
        const tx = db.transaction(STORE, mode), q = op(tx.objectStore(STORE));
        tx.oncomplete = () => end(q.result);
        tx.onerror = tx.onabort = () => end(null);       // a full disk only means: downloaded again next time
      } catch { end(null); }
    };
  });
  return {
    get: async (key) => { const v = await run('readonly', (s) => s.get(key)); return v ? new Uint8Array(v) : null; },
    put: (key, bytes) => run('readwrite', (s) => s.put(bytes.buffer, key)),
  };
}
