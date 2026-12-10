'use strict';

// Stream tests for the abrotli Node.js addon: chunked round-trips, params,
// flush(), error emission, destroy/close, and back-pressure.
//
// The addon lives at the repository root (package entry), so from node/test/
// it is required as '../..'. The addon is built by node-gyp on install.

const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const zlib = require('node:zlib');
const crypto = require('node:crypto');
const { Readable, Writable } = require('node:stream');
const { pipeline } = require('node:stream/promises');

const abrotli = require('../..');
const { constants } = require('node:zlib');

const TESTDATA_DIR = path.join(__dirname, '..', '..', 'tests', 'testdata');

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

function readTestdata(name) {
  try {
    return fs.readFileSync(path.join(TESTDATA_DIR, name));
  } catch {
    return null;
  }
}

// Build a ~targetBytes text sample from tests/testdata when present.
function makeSample(targetBytes) {
  const parts = [];
  let total = 0;
  for (const name of ['alice29.txt', 'asyoulik.txt', 'lcet10.txt', 'plrabn12.txt']) {
    const buf = readTestdata(name);
    if (!buf || buf.length === 0) continue;
    parts.push(buf);
    total += buf.length;
    if (total >= targetBytes) break;
  }
  if (total < targetBytes) {
    // Testdata absent or insufficient: top up with deterministic, compressible text.
    const base = Buffer.from(
      'the quick brown fox jumps over the lazy dog. ' +
      'pack my box with five dozen liquor jugs. ' +
      '0123456789 abcdefghijklmnopqrstuvwxyz\n'
    );
    while (total < targetBytes) {
      const take = Math.min(base.length, targetBytes - total);
      parts.push(base.subarray(0, take));
      total += take;
    }
  }
  const out = Buffer.concat(parts);
  assert.ok(out.length >= targetBytes, 'sample should reach target size');
  return out.subarray(0, targetBytes);
}

function chunkAll(buf, size) {
  const chunks = [];
  for (let i = 0; i < buf.length; i += size) chunks.push(buf.subarray(i, i + size));
  return chunks;
}

// Chunking plan for one run. The 1-byte case would mean ~1M writes for 1 MB,
// so per the task it uses 1-byte chunks only for the first 20 KB and larger
// chunks afterwards. Sizes 7 / 4096 / 65536 chunk the whole buffer.
function chunkPlan(buf, size) {
  const chunks = [];
  if (size === 1) {
    const tinyEnd = Math.min(20 * 1024, buf.length);
    for (let i = 0; i < tinyEnd; i++) chunks.push(buf.subarray(i, i + 1));
    for (let i = tinyEnd; i < buf.length; i += 65536) chunks.push(buf.subarray(i, i + 65536));
  } else {
    for (let i = 0; i < buf.length; i += size) chunks.push(buf.subarray(i, i + size));
  }
  return chunks;
}

function makeCollector() {
  const chunks = [];
  const sink = new Writable({
    write(chunk, enc, cb) {
      chunks.push(Buffer.from(chunk));
      cb();
    },
  });
  return { sink, collected: chunks };
}

async function runThrough(source, transform) {
  const { sink, collected } = makeCollector();
  await pipeline(source, transform, sink);
  return Buffer.concat(collected);
}

// Decompress `prefix` (a flushed brotli prefix, possibly without the final
// bit) using a zlib decompress stream. Resolves with whatever was decoded;
// a trailing "unexpected end of file" error on the flushed prefix is fine.
function decompressPrefixWithZlib(prefix) {
  return new Promise((resolve, reject) => {
    const dz = zlib.createBrotliDecompress();
    const out = [];
    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      resolve(Buffer.concat(out));
    };
    dz.on('data', (c) => out.push(Buffer.from(c)));
    dz.on('end', finish);
    dz.on('error', (err) => {
      if (done) return;
      // A flushed prefix legitimately ends without the stream-final bit;
      // anything else is a real problem.
      if (err && (err.code === 'Z_BUF_ERROR' || /end of file/i.test(err.message))) {
        finish();
      } else {
        done = true;
        reject(err);
      }
    });
    dz.end(prefix);
  });
}

// ---------------------------------------------------------------------------
// 1. Chunked round-trips through the compress and decompress streams
// ---------------------------------------------------------------------------

test('createBrotliCompress: 1 MB sample round-trips in 1/7/4096/65536-byte chunks', async () => {
  const sample = makeSample(1024 * 1024);

  for (const size of [1, 7, 4096, 65536]) {
    const chunks = chunkPlan(sample, size);
    const compressed = await runThrough(Readable.from(chunks), abrotli.createBrotliCompress());
    const decoded = zlib.brotliDecompressSync(compressed);
    assert.ok(decoded.equals(sample), `compress round-trip failed for chunk size ${size}`);
  }
});

test('createBrotliDecompress: zlib output round-trips in 1/7/4096/65536-byte chunks', async () => {
  const sample = makeSample(1024 * 1024);
  const zlibCompressed = zlib.brotliCompressSync(sample);

  for (const size of [1, 7, 4096, 65536]) {
    const chunks = chunkPlan(zlibCompressed, size);
    const decoded = await runThrough(Readable.from(chunks), abrotli.createBrotliDecompress());
    assert.ok(decoded.equals(sample), `decompress round-trip failed for chunk size ${size}`);
  }
});

// ---------------------------------------------------------------------------
// 2. params reach the encoder
// ---------------------------------------------------------------------------

test('params: quality 0 output is larger than quality 9 output', () => {
  const sample = makeSample(256 * 1024);

  const q0 = abrotli.brotliCompressSync(sample, {
    params: { [constants.BROTLI_PARAM_QUALITY]: 0 },
  });
  const q9 = abrotli.brotliCompressSync(sample, {
    params: { [constants.BROTLI_PARAM_QUALITY]: 9 },
  });

  assert.ok(q0.length > q9.length,
    `expected quality 0 (${q0.length}) > quality 9 (${q9.length})`);
  assert.ok(zlib.brotliDecompressSync(q0).equals(sample));
  assert.ok(zlib.brotliDecompressSync(q9).equals(sample));
});

// ---------------------------------------------------------------------------
// 3. flush(): written-so-far forms a decodable prefix
// ---------------------------------------------------------------------------

test('flush(): after flush(cb) the emitted bytes decode to what was written', async () => {
  const data = makeSample(64 * 1024);
  const partA = data.subarray(0, 32 * 1024);
  const partB = data.subarray(32 * 1024);

  await new Promise((resolve, reject) => {
    const collected = [];
    const comp = abrotli.createBrotliCompress();
    comp.on('data', (c) => collected.push(Buffer.from(c)));
    comp.on('error', reject);

    comp.write(partA, () => {
      comp.flush(() => {
        const soFar = Buffer.concat(collected);
        decompressPrefixWithZlib(soFar).then((decodedA) => {
          try {
            assert.ok(decodedA.equals(partA), 'flushed prefix should decode to part A');
          } catch (err) {
            return reject(err);
          }
          comp.write(partB, () => {
            comp.end(() => {
              try {
                const full = Buffer.concat(collected);
                const decodedFull = zlib.brotliDecompressSync(full);
                assert.ok(decodedFull.equals(data), 'full output should decode to A+B');
                resolve();
              } catch (err) {
                reject(err);
              }
            });
          });
        }, reject);
      });
    });
  });
});

// ---------------------------------------------------------------------------
// 4. flush: BROTLI_OPERATION_FLUSH option — every write flushes
// ---------------------------------------------------------------------------

test('flush: BROTLI_OPERATION_FLUSH option emits each write before the next', async () => {
  const data = makeSample(32 * 1024);
  const chunkSize = 4096;
  const chunks = chunkAll(data, chunkSize);

  const collected = [];
  const comp = abrotli.createBrotliCompress({ flush: constants.BROTLI_OPERATION_FLUSH });
  comp.on('data', (c) => collected.push(Buffer.from(c)));

  let written = 0;
  for (const chunk of chunks) {
    await new Promise((resolve, reject) => {
      comp.write(chunk, (err) => (err ? reject(err) : resolve()));
    });
    written += chunk.length;
    const prefix = data.subarray(0, written);
    const decoded = await decompressPrefixWithZlib(Buffer.concat(collected));
    assert.ok(decoded.equals(prefix),
      `prefix should decode after writing ${written} bytes`);
  }

  await new Promise((resolve, reject) => {
    comp.end((err) => (err ? reject(err) : resolve()));
  });
  const full = zlib.brotliDecompressSync(Buffer.concat(collected));
  assert.ok(full.equals(data), 'full output should decode to the whole input');
});

// ---------------------------------------------------------------------------
// 5. Decompression end of stream: trailing bytes and truncated streams
// ---------------------------------------------------------------------------

function decompressCollectingError(input) {
  return new Promise((resolve) => {
    const dz = abrotli.createBrotliDecompress();
    const out = [];
    let settled = false;
    dz.on('data', (c) => out.push(Buffer.from(c)));
    dz.on('error', (err) => {
      if (settled) return;
      settled = true;
      resolve({ err, out: Buffer.concat(out) });
    });
    dz.on('end', () => {
      if (settled) return;
      settled = true;
      resolve({ err: null, out: Buffer.concat(out) });
    });
    dz.end(input);
  });
}

test('decompress stream: trailing bytes after the end of the stream are ignored, like node:zlib', async () => {
  const sample = makeSample(16 * 1024);
  const valid = zlib.brotliCompressSync(sample);
  const withGarbage = Buffer.concat([valid, Buffer.from('trailing garbage that is not brotli')]);

  const ours = await decompressCollectingError(withGarbage);
  assert.equal(ours.err, null, 'trailing bytes must not cause an error');
  assert.ok(ours.out.equals(sample), 'output must be the decoded stream only');

  // Reference behaviour: node:zlib's stream decoder ignores them as well.
  const ref = await new Promise((resolve) => {
    const dz = zlib.createBrotliDecompress();
    const out = [];
    dz.on('data', (c) => out.push(c));
    dz.on('error', (err) => resolve({ err, out: Buffer.concat(out) }));
    dz.on('end', () => resolve({ err: null, out: Buffer.concat(out) }));
    dz.end(withGarbage);
  });
  assert.equal(ref.err, null);
  assert.ok(ref.out.equals(sample));
});

test('decompress stream: truncated stream emits Z_BUF_ERROR', async () => {
  const sample = makeSample(16 * 1024);
  const valid = zlib.brotliCompressSync(sample);
  assert.ok(valid.length > 2);
  const truncated = valid.subarray(0, valid.length - 2);

  const { err } = await decompressCollectingError(truncated);
  assert.ok(err, 'expected an error for truncated input');
  assert.strictEqual(err.code, 'Z_BUF_ERROR');
  assert.strictEqual(err.errno, -5);
  assert.match(err.message, /unexpected end of file/);
});

// ---------------------------------------------------------------------------
// 6. destroy() / close() and mass create-destroy
// ---------------------------------------------------------------------------

test('destroy() mid-stream and close(cb) do not crash', async () => {
  const data = makeSample(4096);

  // destroy() mid-stream on a compress stream: must not crash, 'close' fires
  await new Promise((resolve) => {
    const comp = abrotli.createBrotliCompress();
    comp.on('error', () => {}); // a surfaced error here is tolerated; we only require no crash
    comp.on('close', resolve);
    comp.write(data);
    comp.destroy();
  });

  // close(cb) on a fresh compress stream: cb must be called
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('close callback not called')), 5000);
    const comp = abrotli.createBrotliCompress();
    comp.on('error', () => {});
    comp.write(data);
    comp.close(() => {
      clearTimeout(timer);
      resolve();
    });
  });

  // destroy() mid-stream on a decompress stream
  await new Promise((resolve, reject) => {
    const dec = abrotli.createBrotliDecompress();
    dec.on('error', () => {});
    dec.on('close', resolve);
    dec.write(zlib.brotliCompressSync(data).subarray(0, 8));
    dec.destroy();
  });
});

test('creating and destroying 2000+2000 streams without ending does not throw', () => {
  const data = makeSample(128);

  for (let i = 0; i < 2000; i++) {
    const comp = abrotli.createBrotliCompress();
    comp.on('error', () => {});
    comp.write(data);
    comp.destroy();
  }
  for (let i = 0; i < 2000; i++) {
    const dec = abrotli.createBrotliDecompress();
    dec.on('error', () => {});
    dec.write(zlib.brotliCompressSync(data));
    dec.destroy();
  }

  // If running with --expose-gc, force collection to exercise finalizers.
  if (typeof global.gc === 'function') global.gc();
});

// ---------------------------------------------------------------------------
// 7. Back-pressure: 32 MB through compress -> decompress
// ---------------------------------------------------------------------------

test('back-pressure: 32 MB compress->decompress pipeline preserves bytes and sha256', async () => {
  const SIZE = 32 * 1024 * 1024;
  const base = makeSample(64 * 1024);
  const data = Buffer.allocUnsafe(SIZE);
  for (let off = 0; off < SIZE; off += base.length) {
    base.copy(data, off, 0, Math.min(base.length, SIZE - off));
  }

  const sha = (buf) => crypto.createHash('sha256').update(buf).digest('hex');

  const { sink, collected } = makeCollector();
  await pipeline(
    Readable.from(chunkAll(data, 65536)),
    abrotli.createBrotliCompress(),
    abrotli.createBrotliDecompress(),
    sink
  );
  const result = Buffer.concat(collected);

  assert.strictEqual(result.length, data.length);
  assert.strictEqual(sha(result), sha(data));
});