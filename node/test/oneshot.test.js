'use strict';

// One-shot tests for the abrotli Node.js addon (sync, callback and promise
// APIs).  Streams are covered elsewhere; this file sticks to the one-shot
// surface described in node/README.md:
//
//   - package entry point: require("../..")            (repo root package)
//   - promise module:      require("../lib/promises.js")
//
// Test data comes from tests/testdata/*.txt when present, otherwise a
// fixed-seed PRNG generates English-like text, so the suite is reproducible
// on any checkout.  All random inputs use a fixed-seed PRNG (never
// crypto.randomBytes) to keep runs deterministic.
//
// Time budget: the whole suite is kept well under ~20 s on a fast CPU by
// capping quality 10/11 inputs at <= 256 KB and avoiding zlib compression of
// the 16 MiB input at high quality (only abrotli compresses it there;
// decompression is quality independent).

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const zlib = require('node:zlib');

// `require('node:test')` exposes the test function directly on some Node.js
// versions and as its `.test` property on others; accept either.
const nodeTest = require('node:test');
const test = typeof nodeTest === 'function' ? nodeTest : nodeTest.test;

const abrotli = require('../..');
const promises = require('../lib/promises.js');

const ZC = zlib.constants;
const TESTDATA_DIR = path.join(__dirname, '..', '..', 'tests', 'testdata');

// ---------------------------------------------------------------------------
// Fixed-seed PRNG helpers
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

// `size` bytes of (statistically) incompressible data.
function buildIncompressible(size, seed) {
  const rng = mulberry32(seed);
  const buf = Buffer.allocUnsafe(size);
  for (let i = 0; i < size; i++) buf[i] = (rng() * 256) | 0;
  return buf;
}

const WORDS = (
  'the of and to in a is that it for as with was on be at by i this have from ' +
  'or one had not but what all were when we there can your which their said if ' +
  'do will each about how up out them then she many some so these would other ' +
  'into has more her two like him see time could no make than first been its who ' +
  'now people my made over did down only way find water long little very after ' +
  'words called just where most know get through back much before go good new ' +
  'write our used man too any day same right look think also around another ' +
  'come came work three word must because does part even place well such here ' +
  'take why things help put years different away again'
).split(' ');

// Pseudo-random English-like text of approximately `targetBytes` bytes.
function buildEnglishLikeText(targetBytes) {
  const rng = mulberry32(0x5eedf00d);
  const chunks = [];
  let total = 0;
  while (total < targetBytes) {
    const sentence = [];
    const nWords = 3 + Math.floor(rng() * 9);
    for (let i = 0; i < nWords; i++) {
      sentence.push(WORDS[Math.floor(rng() * WORDS.length)]);
    }
    let s = sentence.join(' ');
    s = s.charAt(0).toUpperCase() + s.slice(1);
    const r = rng();
    s += r < 0.5 ? '.' : r < 0.8 ? ',' : '!';
    const b = Buffer.from(s + ' ', 'utf8');
    chunks.push(b);
    total += b.length;
  }
  return Buffer.concat(chunks).subarray(0, targetBytes);
}

// ---------------------------------------------------------------------------
// Mixed text sample (~200 KB) from tests/testdata, with a graceful fallback
// ---------------------------------------------------------------------------

const TESTDATA_FILES = ['alice29.txt', 'asyoulik.txt', 'lcet10.txt', 'plrabn12.txt'];

function readTestdataFiles() {
  const out = [];
  for (const name of TESTDATA_FILES) {
    try {
      const buf = fs.readFileSync(path.join(TESTDATA_DIR, name));
      if (buf.length > 0) out.push(buf);
    } catch {
      // Missing or unreadable: skip gracefully.
    }
  }
  return out;
}

function buildMixedTextSample(targetBytes = 200 * 1024) {
  const files = readTestdataFiles();
  if (files.length > 0) {
    const perFile = Math.max(1, Math.ceil(targetBytes / files.length));
    const parts = [];
    for (const buf of files) parts.push(buf.subarray(0, Math.min(perFile, buf.length)));
    const concat = Buffer.concat(parts);
    return concat.subarray(0, Math.min(concat.length, targetBytes));
  }
  // No test data on disk: fall back to generated English-like text.
  return buildEnglishLikeText(targetBytes);
}

let sampleCache = null;
function mixedTextSample() {
  if (sampleCache === null) sampleCache = buildMixedTextSample();
  return sampleCache;
}

// 16 MiB built by repeating the text sample, then varying a deterministic
// subset of bytes so the content is not a pure repeat.
function buildLargeInput(size) {
  const sample = mixedTextSample();
  assert.ok(sample.length > 0, 'text sample must not be empty');
  const big = Buffer.allocUnsafe(size);
  for (let off = 0; off < size; ) {
    const n = Math.min(sample.length, size - off);
    sample.copy(big, off, 0, n);
    off += n;
  }
  const rng = mulberry32(0x1337beef);
  for (let off = 0; off < size; off += 4099) {
    big[off] = (rng() * 256) | 0;
  }
  return big;
}

// ---------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------

const QUALITIES = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11];

// For every quality 0..11 check all three directions:
//   abrotli -> abrotli, abrotli -> node:zlib, node:zlib -> abrotli.
function assertRoundTrips(input, label) {
  for (const q of QUALITIES) {
    const opts = { params: { [ZC.BROTLI_PARAM_QUALITY]: q } };
    const ctx = `${label}, quality ${q}`;

    const c = abrotli.brotliCompressSync(input, opts);
    assert.ok(Buffer.isBuffer(c), `${ctx}: brotliCompressSync must return a Buffer`);
    const d1 = abrotli.brotliDecompressSync(c);
    assert.ok(d1.equals(input), `${ctx}: abrotli -> abrotli round trip mismatch`);
    const d2 = zlib.brotliDecompressSync(c);
    assert.ok(d2.equals(input), `${ctx}: abrotli -> node:zlib interop mismatch`);

    const z = zlib.brotliCompressSync(input, opts);
    assert.ok(Buffer.isBuffer(z), `${ctx}: zlib.brotliCompressSync must return a Buffer`);
    const d3 = abrotli.brotliDecompressSync(z);
    assert.ok(d3.equals(input), `${ctx}: node:zlib -> abrotli interop mismatch`);
  }
}

function isInvalidArgTypeError(err) {
  return err instanceof TypeError && err.code === 'ERR_INVALID_ARG_TYPE';
}

function describeValue(v) {
  if (v === null) return 'null';
  if (typeof v === 'number') return `number ${v}`;
  return typeof v;
}

// ---------------------------------------------------------------------------
// 1. Round trips for every quality, in all directions and input classes
// ---------------------------------------------------------------------------

test('round trips for every quality 0..11 (abrotli<->abrotli, both interop directions)', async (t) => {
  const text = mixedTextSample();
  assert.ok(text.length > 0, 'text sample must not be empty');

  await t.test('mixed text (~200 KB)', () => assertRoundTrips(text, 'mixed text'));
  await t.test('incompressible 64 KB (fixed-seed PRNG)', () =>
    assertRoundTrips(buildIncompressible(64 * 1024, 0xa11ce), 'incompressible 64 KB'));
  await t.test('empty input', () => assertRoundTrips(Buffer.alloc(0), 'empty'));
  await t.test('one byte', () => assertRoundTrips(Buffer.from([0x42]), 'one byte'));
});

// ---------------------------------------------------------------------------
// 2. Modes and window sizes at quality 5, decoded by node:zlib
// ---------------------------------------------------------------------------

test('modes (GENERIC/TEXT/FONT) x lgwin (10/16/22/24) at quality 5, decoded by node:zlib', () => {
  const sample = mixedTextSample().subarray(0, 128 * 1024);
  assert.ok(sample.length > 0, 'text sample must not be empty');

  for (const mode of [ZC.BROTLI_MODE_GENERIC, ZC.BROTLI_MODE_TEXT, ZC.BROTLI_MODE_FONT]) {
    for (const lgwin of [10, 16, 22, 24]) {
      const opts = {
        params: {
          [ZC.BROTLI_PARAM_QUALITY]: 5,
          [ZC.BROTLI_PARAM_MODE]: mode,
          [ZC.BROTLI_PARAM_LGWIN]: lgwin,
        },
      };
      const label = `mode ${mode}, lgwin ${lgwin}`;
      const c = abrotli.brotliCompressSync(sample, opts);
      assert.ok(Buffer.isBuffer(c), `${label}: brotliCompressSync must return a Buffer`);
      assert.ok(
        abrotli.brotliDecompressSync(c).equals(sample),
        `${label}: abrotli round trip mismatch`
      );
      assert.ok(
        zlib.brotliDecompressSync(c).equals(sample),
        `${label}: node:zlib could not decode the abrotli output`
      );
    }
  }
});

// ---------------------------------------------------------------------------
// 3. Input types and invalid inputs
// ---------------------------------------------------------------------------

test('input types: string/Buffer/TypedArray/DataView/ArrayBuffer; invalid types throw TypeError', async () => {
  // Payload: a slice of the text sample plus multi-byte UTF-8, kept at an
  // even length so Uint16Array views work.  The suffix ends with '\n', so a
  // one-byte trim (if needed) cannot split a multi-byte character.
  let payload = Buffer.concat([
    mixedTextSample().subarray(0, 4096),
    Buffer.from(' café ☃ ✓ fin\n', 'utf8'),
  ]);
  if ((payload.length & 1) !== 0) payload = payload.subarray(0, payload.length - 1);
  assert.ok(payload.length >= 1024, 'payload sanity');
  const expected = payload;

  const cases = [];

  // string (UTF-8)
  cases.push(['string', payload.toString('utf8')]);

  // Buffer
  cases.push(['Buffer', payload]);

  // standalone Uint8Array
  const u8 = new Uint8Array(payload.length);
  u8.set(payload);
  cases.push(['Uint8Array', u8]);

  // Uint8Array view at an odd byteOffset inside a bigger buffer
  const abOdd8 = new ArrayBuffer(payload.length + 32);
  new Uint8Array(abOdd8).set(payload, 7);
  cases.push(['Uint8Array view at odd byteOffset', new Uint8Array(abOdd8, 7, payload.length)]);

  // Uint16Array subarray of a bigger buffer at an odd element index.  Typed
  // array views must be 2-byte aligned, so the odd offset is in elements:
  // element 33 -> byteOffset 66 (non-zero, not 8-byte aligned).
  const abU16 = new ArrayBuffer(128 + payload.length + 64);
  new Uint8Array(abU16).set(payload, 66);
  const u16all = new Uint16Array(abU16);
  cases.push([
    'Uint16Array subarray (odd element index) of a bigger buffer',
    u16all.subarray(33, 33 + (payload.length >> 1)),
  ]);

  // DataView (exact buffer, and at an odd byteOffset)
  const abDV = new ArrayBuffer(payload.length);
  new Uint8Array(abDV).set(payload);
  cases.push(['DataView', new DataView(abDV)]);
  const abDVOdd = new ArrayBuffer(payload.length + 16);
  new Uint8Array(abDVOdd).set(payload, 5);
  cases.push(['DataView at odd byteOffset', new DataView(abDVOdd, 5, payload.length)]);

  // ArrayBuffer holding exactly the payload bytes
  cases.push(['ArrayBuffer', abDV]);

  let first = null;
  for (const [label, input] of cases) {
    const c = abrotli.brotliCompressSync(input);
    assert.ok(Buffer.isBuffer(c), `${label}: brotliCompressSync must return a Buffer`);
    assert.ok(c.length > 0, `${label}: compressed output must not be empty`);
    if (first === null) {
      first = c;
    } else {
      // Identical bytes with identical options must compress identically.
      assert.ok(c.equals(first), `${label}: same bytes must compress identically`);
    }
    const d = abrotli.brotliDecompressSync(c);
    assert.ok(Buffer.isBuffer(d), `${label}: brotliDecompressSync must return a Buffer`);
    assert.ok(d.equals(expected), `${label}: decompressed bytes differ`);
  }

  // Invalid input types: number, null, object.
  for (const bad of [42, null, {}]) {
    const what = describeValue(bad);
    assert.throws(
      () => abrotli.brotliCompressSync(bad),
      isInvalidArgTypeError,
      `brotliCompressSync(${what}) must throw TypeError ERR_INVALID_ARG_TYPE`
    );
    assert.throws(
      () => abrotli.brotliDecompressSync(bad),
      isInvalidArgTypeError,
      `brotliDecompressSync(${what}) must throw TypeError ERR_INVALID_ARG_TYPE`
    );
  }

  // Promise path rejects with the same error shape.
  await assert.rejects(abrotli.brotliCompressAsync(42), isInvalidArgTypeError);

  // Callback path: like node:zlib, invalid input types throw synchronously
  // (the callback is never called). node:zlib quietly treats `null` as empty
  // input in the callback form only; abrotli throws for it consistently.
  for (const bad of [42, null, {}]) {
    assert.throws(
      () => abrotli.brotliCompress(bad, () => assert.fail('callback must not run')),
      isInvalidArgTypeError,
      `brotliCompress(${describeValue(bad)}, cb) must throw TypeError ERR_INVALID_ARG_TYPE`
    );
  }
});

// ---------------------------------------------------------------------------
// 4. Callback API, promise API, 64 concurrent calls
// ---------------------------------------------------------------------------

test('callback and promise APIs, including 64 concurrent calls', async () => {
  const input = mixedTextSample().subarray(0, 32 * 1024);
  assert.ok(input.length > 0, 'text sample must not be empty');
  const optsQ5 = { params: { [ZC.BROTLI_PARAM_QUALITY]: 5 } };
  const variant = (i) => input.subarray(0, 8 * 1024 + i * 256);

  // --- callback API: brotliCompress(buf, cb) -------------------------------
  const cbDefault = await new Promise((resolve, reject) => {
    const ret = abrotli.brotliCompress(input, (err, out) => (err ? reject(err) : resolve(out)));
    assert.equal(ret, undefined, 'brotliCompress must return undefined');
  });
  assert.ok(Buffer.isBuffer(cbDefault), 'callback result must be a Buffer');
  assert.ok(abrotli.brotliDecompressSync(cbDefault).equals(input), 'default-opts round trip');

  const cbDecompressed = await new Promise((resolve, reject) => {
    const ret = abrotli.brotliDecompress(cbDefault, (err, out) =>
      err ? reject(err) : resolve(out)
    );
    assert.equal(ret, undefined, 'brotliDecompress must return undefined');
  });
  assert.ok(cbDecompressed.equals(input), 'callback decompress mismatch');

  // --- callback API: brotliCompress(buf, opts, cb) --------------------------
  const optsText = {
    params: {
      [ZC.BROTLI_PARAM_QUALITY]: 3,
      [ZC.BROTLI_PARAM_LGWIN]: 16,
      [ZC.BROTLI_PARAM_MODE]: ZC.BROTLI_MODE_TEXT,
    },
  };
  const cbOpts = await new Promise((resolve, reject) => {
    const ret = abrotli.brotliCompress(input, optsText, (err, out) =>
      err ? reject(err) : resolve(out)
    );
    assert.equal(ret, undefined, 'brotliCompress(buf, opts, cb) must return undefined');
  });
  assert.ok(abrotli.brotliDecompressSync(cbOpts).equals(input), 'opts round trip mismatch');

  // --- 64 concurrent callback calls, all verified ---------------------------
  const N = 64;
  await new Promise((resolve, reject) => {
    let pending = N;
    for (let i = 0; i < N; i++) {
      const data = variant(i);
      abrotli.brotliCompress(data, optsQ5, (err, out) => {
        if (err) {
          reject(err);
          return;
        }
        try {
          assert.ok(Buffer.isBuffer(out), `call ${i}: result must be a Buffer`);
          assert.ok(abrotli.brotliDecompressSync(out).equals(data), `call ${i}: abrotli mismatch`);
          assert.ok(zlib.brotliDecompressSync(out).equals(data), `call ${i}: zlib mismatch`);
        } catch (e) {
          reject(e);
          return;
        }
        if (--pending === 0) resolve();
      });
    }
  });

  // --- 64 concurrent brotliCompressAsync / brotliDecompressAsync calls ------
  const variants = Array.from({ length: N }, (_, i) => variant(i));
  const compAsync = await Promise.all(variants.map((v) => abrotli.brotliCompressAsync(v)));
  const decAsync = await Promise.all(compAsync.map((c) => abrotli.brotliDecompressAsync(c)));
  decAsync.forEach((d, i) => assert.ok(d.equals(variants[i]), `brotliCompressAsync result ${i} mismatch`));

  // --- ../lib/promises.js: brotliCompress / brotliDecompress ----------------
  assert.equal(typeof promises.brotliCompress, 'function', 'promises.brotliCompress missing');
  assert.equal(typeof promises.brotliDecompress, 'function', 'promises.brotliDecompress missing');

  const single = promises.brotliCompress(variants[0]);
  assert.ok(single instanceof Promise, 'promises.brotliCompress must return a Promise');
  assert.ok(abrotli.brotliDecompressSync(await single).equals(variants[0]), 'promises single round trip');

  const pComp = await Promise.all(variants.map((v) => promises.brotliCompress(v, optsQ5)));
  const pDec = await Promise.all(pComp.map((c) => promises.brotliDecompress(c)));
  pDec.forEach((d, i) => assert.ok(d.equals(variants[i]), `promises.js result ${i} mismatch`));
});

// ---------------------------------------------------------------------------
// 5. Large input (16 MiB) at quality 5 and 9
// ---------------------------------------------------------------------------

test('16 MiB input at quality 5 and 9 (round trips + zlib decode)', () => {
  const size = 16 * 1024 * 1024;
  const big = buildLargeInput(size);
  assert.equal(big.length, size);

  for (const q of [5, 9]) {
    const opts = { params: { [ZC.BROTLI_PARAM_QUALITY]: q } };
    const c = abrotli.brotliCompressSync(big, opts);
    assert.ok(Buffer.isBuffer(c), `quality ${q}: result must be a Buffer`);
    assert.ok(
      c.length < size / 4,
      `quality ${q}: repeated text should compress well (got ${c.length} bytes)`
    );
    const d1 = abrotli.brotliDecompressSync(c);
    assert.ok(d1.equals(big), `quality ${q}: abrotli round trip mismatch`);
    const d2 = zlib.brotliDecompressSync(c);
    assert.ok(d2.equals(big), `quality ${q}: node:zlib decode mismatch`);
  }
});

// ---------------------------------------------------------------------------
// 6. Metadata
// ---------------------------------------------------------------------------

test('metadata: isa, version, constants, cpuFeatures', () => {
  assert.ok(
    abrotli.isa === 'avx2' || abrotli.isa === 'avx512',
    `isa must be 'avx2' or 'avx512', got ${abrotli.isa}`
  );
  if (process.env.ABROTLI_ISA) {
    assert.equal(abrotli.isa, process.env.ABROTLI_ISA, 'isa must honor ABROTLI_ISA');
  }

  assert.match(String(abrotli.version), /^\d+\.\d+\.\d+$/, `bad version: ${abrotli.version}`);

  assert.equal(typeof abrotli.constants, 'object');
  assert.ok(abrotli.constants !== null);
  let mirrored = 0;
  for (const key of Object.keys(ZC)) {
    if (!key.startsWith('BROTLI_')) continue;
    mirrored += 1;
    assert.ok(
      Object.prototype.hasOwnProperty.call(abrotli.constants, key),
      `missing constant ${key}`
    );
    assert.equal(abrotli.constants[key], ZC[key], `constant ${key} must match node:zlib`);
  }
  assert.ok(mirrored > 0, 'expected BROTLI_* constants in node:zlib');

  assert.equal(typeof abrotli.cpuFeatures, 'object');
  assert.ok(abrotli.cpuFeatures !== null);
  assert.equal(abrotli.cpuFeatures.avx2, true, 'cpuFeatures.avx2 must be true');
  assert.equal(abrotli.cpuFeatures.bmi2, true, 'cpuFeatures.bmi2 must be true');
});
