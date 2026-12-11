'use strict';

// Error-shape tests for the abrotli Node.js addon.
//
// Every scenario is checked across all three delivery modes (sync throw,
// callback err, promise rejection) and, where node:zlib has an equivalent,
// compared field-by-field against what node:zlib produces for the same input.
//
// The addon lives at the repository root (package entry), so from node/test/
// it is required as '../..'.

const { test } = require('node:test');
const assert = require('node:assert/strict');
const zlib = require('node:zlib');

const abrotli = require('../..');

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

function captureSync(fn) {
  try {
    return { err: null, result: fn() };
  } catch (err) {
    return { err };
  }
}

function captureCallback(makeCall) {
  return new Promise((resolve) => {
    let settled = false;
    const settle = (outcome) => {
      if (!settled) {
        settled = true;
        resolve(outcome);
      }
    };
    try {
      makeCall((err, result) => settle({ err: err || null, result }));
    } catch (err) {
      // Some option-validation errors may surface synchronously; tolerate both.
      settle({ err });
    }
  });
}

async function capturePromise(fn) {
  try {
    return { err: null, result: await fn() };
  } catch (err) {
    return { err };
  }
}

// Run the sync / callback / promise variants and return the three errors.
async function threeErrors({ sync, callback, promise }) {
  const syncErr = captureSync(sync).err;
  const cbErr = (await captureCallback(callback)).err;
  const promErr = (await capturePromise(promise)).err;
  return { sync: syncErr, callback: cbErr, promise: promErr };
}

function assertErrShape(err, expected, label) {
  assert.ok(err, `${label}: expected an error`);
  assert.ok(typeof err.message === 'string' && err.message.length > 0,
    `${label}: expected a non-empty message`);
  if (expected.class) {
    assert.ok(err instanceof expected.class,
      `${label}: expected ${expected.class.name}, got ${err.constructor.name}`);
  }
  if (expected.code !== undefined) {
    assert.strictEqual(err.code, expected.code, `${label}: code`);
  }
  if (expected.errno !== undefined) {
    assert.strictEqual(err.errno, expected.errno, `${label}: errno`);
  }
  if (expected.message instanceof RegExp) {
    assert.match(err.message, expected.message, `${label}: message`);
  } else if (typeof expected.message === 'string') {
    assert.strictEqual(err.message, expected.message, `${label}: message`);
  }
}

function assertAllModes(errors, expected, name) {
  for (const [mode, err] of Object.entries(errors)) {
    assertErrShape(err, expected, `${name} [${mode}]`);
  }
}

// Compare each mode's error against a node:zlib reference error.
function assertSameAsZlib(errors, ref, name, fields) {
  assert.ok(ref, `${name}: node:zlib produced no reference error`);
  for (const [mode, err] of Object.entries(errors)) {
    assert.ok(err, `${name} [${mode}]: expected an error`);
    for (const f of fields) {
      if (f === 'class') {
        assert.strictEqual(err.constructor.name, ref.constructor.name,
          `${name} [${mode}]: class`);
      } else if (f === 'message') {
        assert.strictEqual(err.message, ref.message, `${name} [${mode}]: message`);
      } else if (f === 'code') {
        assert.strictEqual(err.code, ref.code, `${name} [${mode}]: code`);
      } else if (f === 'errno') {
        assert.strictEqual(err.errno, ref.errno, `${name} [${mode}]: errno`);
      }
    }
  }
}

const sample = Buffer.from('abrotli error-test sample data. '.repeat(2000));

// ---------------------------------------------------------------------------
// 1. Truncated input (valid stream minus its last 2 bytes)
// ---------------------------------------------------------------------------

test('decompress truncated input: Z_BUF_ERROR / -5, matches zlib', async () => {
  const valid = zlib.brotliCompressSync(sample);
  const truncated = valid.subarray(0, valid.length - 2);

  const errors = await threeErrors({
    sync: () => abrotli.brotliDecompressSync(truncated),
    callback: (cb) => abrotli.brotliDecompress(truncated, cb),
    promise: () => abrotli.brotliDecompressAsync(truncated),
  });

  assertAllModes(errors, {
    class: Error,
    code: 'Z_BUF_ERROR',
    errno: -5,
    message: /unexpected end of file/,
  }, 'truncated');

  const zlibRef = captureSync(() => zlib.brotliDecompressSync(truncated)).err;
  assertSameAsZlib(errors, zlibRef, 'truncated vs zlib', ['class', 'message', 'code', 'errno']);
});

// ---------------------------------------------------------------------------
// 2. Corrupt input
// ---------------------------------------------------------------------------

test('decompress corrupt input: ERR_<decoder> error, matches zlib', async () => {
  const corrupt = Buffer.from('hello world garbage');

  const errors = await threeErrors({
    sync: () => abrotli.brotliDecompressSync(corrupt),
    callback: (cb) => abrotli.brotliDecompress(corrupt, cb),
    promise: () => abrotli.brotliDecompressAsync(corrupt),
  });

  // Documented shape: Error, code = "ERR_" + decoder error name, negative errno.
  assertAllModes(errors, { class: Error }, 'corrupt');
  for (const [mode, err] of Object.entries(errors)) {
    assert.ok(typeof err.code === 'string' && err.code.startsWith('ERR_'),
      `corrupt [${mode}]: code should start with "ERR_", got ${err.code}`);
    assert.ok(typeof err.errno === 'number' && err.errno < 0,
      `corrupt [${mode}]: errno should be negative, got ${err.errno}`);
  }

  const zlibRef = captureSync(() => zlib.brotliDecompressSync(corrupt)).err;
  assertSameAsZlib(errors, zlibRef, 'corrupt vs zlib', ['class', 'message', 'code', 'errno']);
});

// ---------------------------------------------------------------------------
// 3. Empty input to decompress (zlib gives Z_BUF_ERROR)
// ---------------------------------------------------------------------------

test('decompress empty input: Z_BUF_ERROR, matches zlib', async () => {
  const empty = Buffer.alloc(0);

  const errors = await threeErrors({
    sync: () => abrotli.brotliDecompressSync(empty),
    callback: (cb) => abrotli.brotliDecompress(empty, cb),
    promise: () => abrotli.brotliDecompressAsync(empty),
  });

  assertAllModes(errors, { class: Error, code: 'Z_BUF_ERROR', errno: -5 }, 'empty');

  const zlibRef = captureSync(() => zlib.brotliDecompressSync(empty)).err;
  assertSameAsZlib(errors, zlibRef, 'empty vs zlib', ['class', 'message', 'code', 'errno']);
});

// ---------------------------------------------------------------------------
// 4. maxOutputLength
// ---------------------------------------------------------------------------

test('maxOutputLength: RangeError ERR_BUFFER_TOO_LARGE when exceeded; ok when exact', async () => {
  const input = Buffer.from('a'.repeat(100000));
  const compressed = abrotli.brotliCompressSync(input);
  const exactSize = input.length;

  // Exceeded: maxOutputLength 1000 < 100000.
  const errors = await threeErrors({
    sync: () => abrotli.brotliDecompressSync(compressed, { maxOutputLength: 1000 }),
    callback: (cb) => abrotli.brotliDecompress(compressed, { maxOutputLength: 1000 }, cb),
    promise: () => abrotli.brotliDecompressAsync(compressed, { maxOutputLength: 1000 }),
  });
  assertAllModes(errors, {
    class: RangeError,
    code: 'ERR_BUFFER_TOO_LARGE',
    message: /Cannot create a Buffer larger than \d+ bytes/,
  }, 'maxOutputLength exceeded');

  // node:zlib has no maxOutputLength option, so there is no zlib reference here.

  // Exactly equal to the output size succeeds.
  const ok = abrotli.brotliDecompressSync(compressed, { maxOutputLength: exactSize });
  assert.ok(Buffer.isBuffer(ok));
  assert.strictEqual(ok.length, exactSize);
  assert.ok(ok.equals(input));

  const okPromise = await abrotli.brotliDecompressAsync(compressed, { maxOutputLength: exactSize });
  assert.ok(okPromise.equals(input));
});

// ---------------------------------------------------------------------------
// 5. Unknown param key
// ---------------------------------------------------------------------------

test('unknown params key 999: RangeError ERR_BROTLI_INVALID_PARAM', async () => {
  const input = Buffer.from('some data to compress');

  const errors = await threeErrors({
    sync: () => abrotli.brotliCompressSync(input, { params: { 999: 1 } }),
    callback: (cb) => abrotli.brotliCompress(input, { params: { 999: 1 } }, cb),
    promise: () => abrotli.brotliCompressAsync(input, { params: { 999: 1 } }),
  });
  assertAllModes(errors, {
    class: RangeError,
    code: 'ERR_BROTLI_INVALID_PARAM',
    message: /is not a valid Brotli parameter/,
  }, 'unknown param');

  // node:zlib does not validate Brotli param keys, so there is no zlib reference.
});

// ---------------------------------------------------------------------------
// 6. chunkSize out of range
// ---------------------------------------------------------------------------

test('chunkSize 10: RangeError ERR_OUT_OF_RANGE', async () => {
  const input = Buffer.from('some data to compress');

  const errors = await threeErrors({
    sync: () => abrotli.brotliCompressSync(input, { chunkSize: 10 }),
    callback: (cb) => abrotli.brotliCompress(input, { chunkSize: 10 }, cb),
    promise: () => abrotli.brotliCompressAsync(input, { chunkSize: 10 }),
  });
  assertAllModes(errors, {
    class: RangeError,
    code: 'ERR_OUT_OF_RANGE',
    message: /out of range/i,
  }, 'chunkSize out of range');

  // node:zlib does not validate chunkSize for one-shot Brotli calls, so there
  // is no zlib reference here.
});

// ---------------------------------------------------------------------------
// 6b. maxOutputLength on streams: ERR_INVALID_ARG_VALUE
// ---------------------------------------------------------------------------

test('streams reject maxOutputLength with ERR_INVALID_ARG_VALUE', () => {
  for (const factory of [abrotli.createBrotliCompress, abrotli.createBrotliDecompress]) {
    assert.throws(
      () => factory({ maxOutputLength: 100 }),
      (err) => err instanceof TypeError && err.code === 'ERR_INVALID_ARG_VALUE');
  }
});

// ---------------------------------------------------------------------------
// 7. Invalid input type
// ---------------------------------------------------------------------------

test('invalid input type: TypeError ERR_INVALID_ARG_TYPE, matches zlib', async () => {
  const bad = 123; // not string / Buffer / TypedArray / DataView / ArrayBuffer

  const errors = await threeErrors({
    sync: () => abrotli.brotliDecompressSync(bad),
    callback: (cb) => abrotli.brotliDecompress(bad, cb),
    promise: () => abrotli.brotliDecompressAsync(bad),
  });
  assertAllModes(errors, { class: TypeError, code: 'ERR_INVALID_ARG_TYPE' }, 'invalid type');

  const zlibRef = captureSync(() => zlib.brotliDecompressSync(bad)).err;
  // zlib's message text differs in detail from abrotli's, so compare class+code.
  assertSameAsZlib(errors, zlibRef, 'invalid type vs zlib', ['class', 'code']);
});