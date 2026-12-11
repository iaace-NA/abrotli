'use strict';

// worker_threads tests for the abrotli Node.js addon.
//
//   1. 4 concurrent workers each run 50 seeded round trips (sync, callback and
//      promise APIs, qualities 1..9) and report { isa, checksum, count }; the
//      main thread recomputes the expected checksums from the same PRNG.
//   2. 8 sequential workers that only load the module and exit cleanly.
//   3. A worker terminated while 20 async 1 MB compressions are in flight; the
//      main thread must stay healthy afterwards.
//
// Workers inherit process.env by default, so ABROTLI_ISA propagates and each
// worker must load the same ISA variant as the main thread.  All data comes
// from a fixed-seed PRNG (mulberry32) so runs are reproducible.

const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const path = require('node:path');
const { Worker } = require('node:worker_threads');

// `require('node:test')` exposes the test function directly on some Node.js
// versions and as its `.test` property on others; accept either.
const nodeTest = require('node:test');
const test = typeof nodeTest === 'function' ? nodeTest : nodeTest.test;

const PKG = path.resolve(__dirname, '..', '..');
const abrotli = require(PKG);

const COUNT = 50;
const MAX_SIZE = 200 * 1024;
const SEEDS = [0x00c0ffee, 0x0badf00d, 0x5eed1234, 0x7e57da7a];

// ---------------------------------------------------------------------------
// Data generation (shared verbatim with the workers via Function#toString)
// ---------------------------------------------------------------------------

// mulberry32: small, fast, fully deterministic for a given seed.
function mulberry32(seed) {
  let a = seed >>> 0;
  return function next() {
    a = (a + 0x6d2b79f5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

// The i-th of `count` inputs for `seed`: size 1 B .. maxSize (index 0 is
// always 1 byte, the last is always maxSize, the rest skew small), content
// alternately English-like text and incompressible random bytes, and the
// quality / API to use for its round trip.
function buildCases(seed, count, maxSize) {
  const WORDS = ('the of and to in a is that it for as with was on be at by this have from ' +
    'or one had not but what all were when we there can your which their said if do will ' +
    'each about how up out them then she many some so these would other into has more her')
    .split(' ');
  const rng = mulberry32(seed);
  const apis = ['sync', 'callback', 'promise'];
  const cases = [];
  for (let i = 0; i < count; i++) {
    let size;
    if (i === 0) size = 1;
    else if (i === count - 1) size = maxSize;
    else size = 1 + Math.floor(Math.pow(rng(), 3) * maxSize);
    const textLike = rng() < 0.5;
    const buf = Buffer.allocUnsafe(size);
    if (textLike) {
      let off = 0;
      while (off < size) {
        const w = WORDS[Math.floor(rng() * WORDS.length)] + (rng() < 0.1 ? '. ' : ' ');
        off += buf.write(w, off, 'latin1');
      }
    } else {
      for (let j = 0; j < size; j++) buf[j] = (rng() * 256) | 0;
    }
    cases.push({ buf, quality: 1 + (i % 9), api: apis[i % 3], textLike });
  }
  return cases;
}

// Body of the round-trip worker: compress + decompress every case with the
// requested API, check each round trip, hash the decompressed bytes.
async function roundTripWorkerMain() {
  const { parentPort, workerData } = require('node:worker_threads');
  const crypto = require('node:crypto');
  const assert = require('node:assert/strict');
  const abrotli = require(workerData.pkg);
  const Q = abrotli.constants.BROTLI_PARAM_QUALITY;
  const cases = buildCases(workerData.seed, workerData.count, workerData.maxSize);
  const hash = crypto.createHash('sha256');
  const cb = (fn, input, opts) => new Promise((resolve, reject) =>
    fn(input, opts, (err, out) => (err ? reject(err) : resolve(out))));
  let count = 0;
  for (let i = 0; i < cases.length; i++) {
    const { buf, quality, api } = cases[i];
    const opts = { params: { [Q]: quality } };
    let c;
    let d;
    if (api === 'sync') {
      c = abrotli.brotliCompressSync(buf, opts);
      d = abrotli.brotliDecompressSync(c);
    } else if (api === 'callback') {
      c = await cb(abrotli.brotliCompress, buf, opts);
      d = await cb(abrotli.brotliDecompress, c, {});
    } else {
      c = await abrotli.brotliCompressAsync(buf, opts);
      d = await abrotli.brotliDecompressAsync(c);
    }
    assert.ok(Buffer.isBuffer(c), `seed ${workerData.seed} case ${i}: compressed output must be a Buffer`);
    assert.ok(d.equals(buf),
      `seed ${workerData.seed} case ${i} (${buf.length} B, q${quality}, ${api}): round trip mismatch`);
    hash.update(d);
    count++;
  }
  parentPort.postMessage({ isa: abrotli.isa, checksum: hash.digest('hex'), count });
}

const ROUND_TRIP_WORKER_CODE = `'use strict';
${mulberry32.toString()}
${buildCases.toString()}
(${roundTripWorkerMain.toString()})().catch((err) => { throw err; });
`;

function expectedChecksum(seed) {
  const hash = crypto.createHash('sha256');
  for (const { buf } of buildCases(seed, COUNT, MAX_SIZE)) hash.update(buf);
  return hash.digest('hex');
}

// Resolve with the worker's first message and its exit code; reject on
// 'error' (an uncaught exception inside the worker).
function runWorker(code, workerData) {
  return new Promise((resolve, reject) => {
    const w = new Worker(code, { eval: true, workerData });
    let message;
    w.once('message', (m) => { message = m; });
    w.once('error', reject);
    w.once('exit', (exitCode) => resolve({ message, exitCode }));
  });
}

// ---------------------------------------------------------------------------
// 1. Concurrent round trips in 4 workers
// ---------------------------------------------------------------------------

test('4 concurrent workers: 50 seeded round trips each (sync/callback/promise, q1..9) match the main thread', async () => {
  const results = await Promise.all(SEEDS.map((seed) =>
    runWorker(ROUND_TRIP_WORKER_CODE, { pkg: PKG, seed, count: COUNT, maxSize: MAX_SIZE })));
  results.forEach(({ message, exitCode }, k) => {
    const seed = SEEDS[k];
    assert.equal(exitCode, 0, `worker ${k} (seed ${seed}) must exit with code 0`);
    assert.ok(message, `worker ${k} (seed ${seed}) must post a result`);
    assert.equal(message.count, COUNT, `worker ${k} (seed ${seed}) must report ${COUNT} round trips`);
    assert.equal(message.isa, abrotli.isa,
      `worker ${k} (seed ${seed}) must load the same ISA variant as the main thread`);
    assert.equal(message.checksum, expectedChecksum(seed),
      `worker ${k} (seed ${seed}) checksum must match the main thread's expected checksum`);
  });
});

// ---------------------------------------------------------------------------
// 2. Load-and-exit workers
// ---------------------------------------------------------------------------

test('8 sequential workers that only load the module exit with code 0', async () => {
  const code = `'use strict';
const { parentPort, workerData } = require('node:worker_threads');
parentPort.postMessage(require(workerData.pkg).isa);
`;
  for (let k = 0; k < 8; k++) {
    const { message, exitCode } = await runWorker(code, { pkg: PKG });
    assert.equal(exitCode, 0, `load-only worker ${k} must exit with code 0`);
    assert.equal(message, abrotli.isa, `load-only worker ${k} must report the main thread's ISA`);
  }
});

// ---------------------------------------------------------------------------
// 3. Terminate with async work in flight
// ---------------------------------------------------------------------------

test('terminating a worker with 20 in-flight 1 MB async compressions leaves the main thread healthy', async () => {
  // English-like text (not a short repeated pattern, which compresses in a
  // few ms): 20 x 1 MB at quality 5 keeps the threadpool busy for ~100 ms on
  // a fast AVX-512 CPU, far longer than the 'started' message + terminate().
  // The input is generated once and shared by all 20 calls (read-only).
  const code = `'use strict';
${mulberry32.toString()}
const { parentPort, workerData } = require('node:worker_threads');
const abrotli = require(workerData.pkg);
const Q = abrotli.constants.BROTLI_PARAM_QUALITY;
const WORDS = 'the of and to in a is that it for as with was on be at by this have from or one had not but what all were when we there can your which their said if do will each about how up out them then she many some so these would other into has more her'.split(' ');
const rng = mulberry32(0x7e1311a7);
const buf = Buffer.allocUnsafe(1024 * 1024);
for (let off = 0; off < buf.length; ) {
  off += buf.write(WORDS[Math.floor(rng() * WORDS.length)] + (rng() < 0.1 ? '. ' : ' '), off, 'latin1');
}
const pending = [];
for (let i = 0; i < 20; i++) pending.push(abrotli.brotliCompressAsync(buf, { params: { [Q]: 5 } }));
parentPort.postMessage('started');
Promise.all(pending).then(() => parentPort.postMessage('done'));
`;
  const w = new Worker(code, { eval: true, workerData: { pkg: PKG } });
  const errors = [];
  const messages = [];
  w.on('error', (err) => errors.push(err));
  w.on('message', (m) => messages.push(m));
  const exited = new Promise((resolve) => w.once('exit', resolve));
  await new Promise((resolve, reject) => {
    w.once('message', resolve);
    w.once('error', reject);
  });
  assert.deepEqual(messages, ['started'], 'worker must report that the compressions were started');
  await w.terminate();
  const exitCode = await exited;
  assert.equal(typeof exitCode, 'number', 'terminated worker must emit exit with a numeric code');
  assert.deepEqual(errors, [], 'terminated worker must not emit error events');
  assert.ok(!messages.includes('done'),
    'the 20 compressions must still have been in flight when the worker was terminated');

  const input = Buffer.from('main thread still healthy after worker.terminate() '.repeat(100), 'latin1');
  const out = abrotli.brotliDecompressSync(abrotli.brotliCompressSync(input));
  assert.ok(out.equals(input), 'main-thread sync round trip after terminate must succeed');
});

// ---------------------------------------------------------------------------
// 4. Transferring input ArrayBuffer mid-compress and mid-stream (pinning)
// ---------------------------------------------------------------------------

test('transferring input ArrayBuffer to a worker mid-brotliCompress does not crash and settles', async () => {
  const sinkCode = `'use strict';
const { parentPort } = require('node:worker_threads');
parentPort.once('message', (ab) => parentPort.postMessage(ab.byteLength));
`;
  const w = new Worker(sinkCode, { eval: true });
  const exited = new Promise((resolve) => w.once('exit', resolve));
  const ab = new ArrayBuffer(2 * 1024 * 1024);
  const view = new Uint8Array(ab);
  for (let i = 0; i < view.length; i++) view[i] = (i * 31) & 0xff;

  const settled = await new Promise((resolve) => {
    abrotli.brotliCompress(view, (err, res) => resolve({ err, res }));
    w.postMessage(ab, [ab]);
  });

  assert.strictEqual(ab.byteLength, 0, 'ArrayBuffer must be detached after transfer');
  assert.ifError(settled.err);
  assert.ok(Buffer.isBuffer(settled.res));
  assert.ok(settled.res.length > 0);
  await w.terminate();
  await exited;
});

test('transferring input ArrayBuffer to a worker mid-stream does not crash and settles', async () => {
  const sinkCode = `'use strict';
const { parentPort } = require('node:worker_threads');
parentPort.once('message', (ab) => parentPort.postMessage(ab.byteLength));
`;
  const w = new Worker(sinkCode, { eval: true });
  const exited = new Promise((resolve) => w.once('exit', resolve));
  const ab = new ArrayBuffer(2 * 1024 * 1024);
  const view = new Uint8Array(ab);
  for (let i = 0; i < view.length; i++) view[i] = (i * 17) & 0xff;

  const stream = abrotli.createBrotliCompress();
  const chunks = [];
  stream.on('data', (c) => chunks.push(c));
  const done = new Promise((resolve, reject) => {
    stream.once('error', reject);
    stream.once('end', resolve);
  });
  const writeSettled = new Promise((resolve, reject) => {
    stream.write(view, (err) => (err ? reject(err) : resolve()));
    w.postMessage(ab, [ab]);
  });

  await writeSettled;
  assert.strictEqual(ab.byteLength, 0, 'ArrayBuffer must be detached after transfer');
  stream.end();
  await done;
  assert.ok(Buffer.concat(chunks).length > 0);
  await w.terminate();
  await exited;
});

if (typeof ArrayBuffer.prototype.resize === 'function') {
  test('resizable ArrayBuffer is copied before async compress so resizing mid-flight preserves pre-resize bytes', async () => {
    const ab = new ArrayBuffer(64 * 1024, { maxByteLength: 256 * 1024 });
    const view = new Uint8Array(ab);
    for (let i = 0; i < view.length; i++) view[i] = (i * 13) & 0xff;
    const expected = Buffer.from(view);

    const p = abrotli.brotliCompressAsync(view);
    ab.resize(0);
    const compressed = await p;
    const roundtrip = abrotli.brotliDecompressSync(compressed);
    assert.ok(roundtrip.equals(expected));
  });
}
