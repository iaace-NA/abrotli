'use strict';

// Tests for BROTLI_PARAM_Q10_SEEDED_SEARCH, the abrotli-specific quality 10
// option: on by default in this package, off when params set it to 0.

const assert = require('node:assert/strict');
const zlib = require('node:zlib');
const nodeTest = require('node:test');
const test = typeof nodeTest === 'function' ? nodeTest : nodeTest.test;

const abrotli = require('../..');
const promises = require('../lib/promises.js');

const C = abrotli.constants;
const KEY = C.BROTLI_PARAM_Q10_SEEDED_SEARCH;

// Repetitive JSON (records with long shared substrings): the input where the
// seeded search changes the match choices. Fixed content, about 300 KB.
function jsonPayload() {
  const rows = [];
  for (let i = 0; i < 1500; i++) {
    rows.push({
      id: i, gameId: 4800000 + (i % 37), region: ['NA1', 'EUW1', 'KR'][i % 3],
      participants: Array.from({ length: 4 }, (_, j) => ({
        puuid: `p-${(i * 7 + j) % 113}-aaaaaaaaaaaaaaaa`, champion: (i + j) % 160,
        stats: { kills: (i * j) % 11, deaths: (i + 3 * j) % 9, assists: (2 * i + j) % 17 },
      })),
    });
  }
  return Buffer.from(JSON.stringify(rows));
}

const input = jsonPayload();
const q10 = (extra) => ({ params: { [C.BROTLI_PARAM_QUALITY]: 10, ...extra } });

test('seeded search: constant is exported and above the upstream parameter range', () => {
  assert.equal(typeof KEY, 'number');
  assert.ok(KEY > C.BROTLI_PARAM_MIN_BASE64_REGION_LEN);
  assert.equal(zlib.constants.BROTLI_PARAM_Q10_SEEDED_SEARCH, undefined);
});

test('seeded search: on by default, 0 opts out, both decode with node:zlib', () => {
  const def = abrotli.brotliCompressSync(input, q10());
  const on = abrotli.brotliCompressSync(input, q10({ [KEY]: 1 }));
  const off = abrotli.brotliCompressSync(input, q10({ [KEY]: 0 }));
  assert.ok(def.equals(on), 'default must equal explicit on');
  assert.ok(!def.equals(off), 'opting out must change the q10 output on this input');
  for (const buf of [def, off]) {
    assert.ok(zlib.brotliDecompressSync(buf).equals(input));
    assert.ok(abrotli.brotliDecompressSync(buf).equals(input));
  }
  // The option costs a little size; keep it well inside the documented range.
  assert.ok(def.length <= off.length * 1.01, `seeded ${def.length} vs ${off.length}`);
});

test('seeded search: only quality 10 is affected', () => {
  for (const q of [5, 9, 11]) {
    const p = { [C.BROTLI_PARAM_QUALITY]: q };
    const a = abrotli.brotliCompressSync(input, { params: p });
    const b = abrotli.brotliCompressSync(input, { params: { ...p, [KEY]: 0 } });
    assert.ok(a.equals(b), `quality ${q} output must not depend on the option`);
  }
});

test('seeded search: callback, promise and stream honour the default and the opt-out', async () => {
  const syncOn = abrotli.brotliCompressSync(input, q10());
  const syncOff = abrotli.brotliCompressSync(input, q10({ [KEY]: 0 }));
  const cb = (opts) => new Promise((res, rej) =>
    abrotli.brotliCompress(input, opts, (e, r) => (e ? rej(e) : res(r))));
  assert.ok((await cb(q10())).equals(syncOn));
  assert.ok((await cb(q10({ [KEY]: 0 }))).equals(syncOff));
  assert.ok((await promises.brotliCompress(input, q10())).equals(syncOn));
  assert.ok((await promises.brotliCompress(input, q10({ [KEY]: 0 }))).equals(syncOff));
  const viaStream = (opts) => new Promise((res, rej) => {
    const sizeHint = { [C.BROTLI_PARAM_SIZE_HINT]: input.length };
    const s = abrotli.createBrotliCompress({ params: { ...opts.params, ...sizeHint } });
    const out = [];
    s.on('data', (d) => out.push(d)).on('end', () => res(Buffer.concat(out))).on('error', rej);
    s.end(input);
  });
  assert.ok((await viaStream(q10())).equals(syncOn));
  assert.ok((await viaStream(q10({ [KEY]: 0 }))).equals(syncOff));
});

test('seeded search: values other than 0 and 1 are rejected', () => {
  assert.throws(() => abrotli.brotliCompressSync(input, q10({ [KEY]: 2 })),
    (e) => e.code === 'ERR_ZLIB_INITIALIZATION_FAILED');
  // Keys between the upstream range and the abrotli key stay invalid.
  assert.throws(() => abrotli.brotliCompressSync(input, { params: { [KEY - 1]: 1 } }),
    (e) => e instanceof RangeError && e.code === 'ERR_BROTLI_INVALID_PARAM');
});
