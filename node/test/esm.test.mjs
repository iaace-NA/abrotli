// ESM surface tests for the abrotli Node.js addon, per node/README.md:
//
//   import * as m from "../lib/index.mjs";          // named exports + default
//   import def from "../lib/index.mjs";
//   import { brotliCompress, brotliDecompress } from "../lib/promises.mjs";
//
// Checks that every function of the one-shot/stream API table is exported as
// a named export, that the default export carries the same surface, and that
// a round trip works through the promise API.

import test from 'node:test';
import assert from 'node:assert/strict';
import zlib from 'node:zlib';

import * as m from '../lib/index.mjs';
import def from '../lib/index.mjs';
import { brotliCompress, brotliDecompress } from '../lib/promises.mjs';

// All functions of the API table in node/README.md.
const API_FUNCTIONS = [
  'brotliCompressSync',
  'brotliDecompressSync',
  'brotliCompress',
  'brotliDecompress',
  'brotliCompressAsync',
  'brotliDecompressAsync',
  'createBrotliCompress',
  'createBrotliDecompress',
  'BrotliCompress',
  'BrotliDecompress',
];

test('ESM: named exports from ../lib/index.mjs', () => {
  for (const name of API_FUNCTIONS) {
    assert.equal(typeof m[name], 'function', `missing named export: ${name}`);
  }

  assert.equal(typeof m.constants, 'object');
  assert.ok(m.constants !== null, 'constants must be an object');
  // Spot-check that the constants mirror node:zlib.
  assert.equal(m.constants.BROTLI_PARAM_QUALITY, zlib.constants.BROTLI_PARAM_QUALITY);
  assert.equal(m.constants.BROTLI_PARAM_LGWIN, zlib.constants.BROTLI_PARAM_LGWIN);
  assert.equal(m.constants.BROTLI_MODE_TEXT, zlib.constants.BROTLI_MODE_TEXT);
  assert.equal(m.constants.BROTLI_OPERATION_FINISH, zlib.constants.BROTLI_OPERATION_FINISH);

  assert.ok(m.isa === 'avx2' || m.isa === 'avx512', `unexpected isa: ${m.isa}`);
  assert.match(String(m.version), /^\d+\.\d+\.\d+$/, `bad version: ${m.version}`);
  assert.equal(typeof m.cpuFeatures, 'object');
  assert.ok(m.cpuFeatures !== null);
});

test('ESM: default export from ../lib/index.mjs', () => {
  assert.ok(def !== null && typeof def === 'object', 'default export must be an object');
  assert.equal(m.default, def, 'namespace .default must be the default export');

  for (const name of API_FUNCTIONS) {
    assert.equal(typeof def[name], 'function', `default export missing: ${name}`);
  }
  assert.equal(typeof def.constants, 'object');
  assert.ok(def.constants !== null);
  assert.equal(typeof def.isa, 'string');
  assert.equal(typeof def.version, 'string');
  assert.equal(typeof def.cpuFeatures, 'object');

  // Functional smoke test through the default export.
  const data = Buffer.from('hello abrotli ESM default export — café ☃ ✓\n', 'utf8');
  const c = def.brotliCompressSync(data);
  assert.ok(Buffer.isBuffer(c), 'default brotliCompressSync must return a Buffer');
  assert.ok(def.brotliDecompressSync(c).equals(data), 'default export round trip mismatch');
});

test('ESM: promise API round trip (../lib/promises.mjs and index.mjs async one-shots)', async () => {
  const data = Buffer.from(
    'the quick brown fox jumps over the lazy dog. pack my box with five dozen liquor jugs. ',
    'utf8'
  );
  // ~7 KB of repetitive English-like text.
  const payload = Buffer.concat(Array.from({ length: 80 }, () => data));

  // Round trip through ../lib/promises.mjs.
  const c = await brotliCompress(payload);
  assert.ok(Buffer.isBuffer(c), 'brotliCompress (promises.mjs) must resolve to a Buffer');
  assert.ok(c.length < payload.length, 'repetitive text should compress');
  const d = await brotliDecompress(c);
  assert.ok(Buffer.isBuffer(d), 'brotliDecompress (promises.mjs) must resolve to a Buffer');
  assert.ok(d.equals(payload), 'promises.mjs round trip mismatch');

  // A few concurrent round trips through index.mjs's async one-shots, with
  // options, to make sure the ESM wrappers pass options through.
  const N = 8;
  const opts = { params: { [zlib.constants.BROTLI_PARAM_QUALITY]: 5 } };
  const inputs = Array.from({ length: N }, (_, i) =>
    Buffer.from(`payload ${i} — café ☃ ${'x'.repeat(i * 37)}\n`, 'utf8')
  );
  const comps = await Promise.all(inputs.map((buf) => m.brotliCompressAsync(buf, opts)));
  const decomps = await Promise.all(comps.map((buf) => m.brotliDecompressAsync(buf)));
  decomps.forEach((buf, i) => assert.ok(buf.equals(inputs[i]), `async result ${i} mismatch`));
});
