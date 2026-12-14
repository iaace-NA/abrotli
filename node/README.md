# abrotli for Node.js

Native Node-API (N-API v8) bindings for abrotli, the AVX2 / AVX-512 optimized Brotli fork in this
repository. The API mirrors the Brotli part of `node:zlib`, so most code can switch by changing the
import. No npm dependencies; the addon is built from source by `node-gyp` on install.

Supported platforms: Linux x64 and Windows 10/11 x64, on CPUs with AVX2 + BMI1 + BMI2 (Intel
Haswell / AMD Excavator, Zen and newer). Node.js 16 or newer (the test suite needs 18 or newer).
Linux is built and tested; the Windows sources pass an MSVC-mode syntax check (clang-cl) but have not
yet been built with MSVC itself.

```bash
npm install git+https://github.com/iaace-NA/abrotli.git
```

Building needs a C compiler: GCC or Clang with `make` and Python 3 on Linux, or Visual Studio 2019/2022
with the "Desktop development with C++" workload and Python 3 on Windows.

## Runtime ISA selection

`node-gyp rebuild` produces four addons in `build/Release/`:

| File | Compiled for | Loaded when |
|---|---|---|
| `cpuid.node` | baseline x86-64 | always, first; reads CPUID and XGETBV |
| `pin.node` | baseline x86-64 | always; classic V8 addon that pins `BackingStore` memory for async calls |
| `abrotli_avx2.node` | AVX2 + BMI1 + BMI2 | by default, whenever the CPU and OS support AVX2 |
| `abrotli_avx512.node` | AVX2 + BMI1/2 + AVX-512 F/BW/VL/DQ (+ VBMI on Linux) | only with `ABROTLI_ISA=avx512`, and only if the CPU and OS (ZMM state in XCR0) support it |

The AVX2 build is the default even on AVX-512 CPUs: on the Zen 5 machine it was tested on, it was as
fast or slightly faster than the AVX-512 build. `ABROTLI_ISA=avx512` selects the AVX-512 build (loading
it on a CPU without AVX-512 throws); `ABROTLI_ISA=avx2` makes the default explicit.
`require('abrotli').isa` reports the variant in use (`'avx2'` or `'avx512'`), and `cpuFeatures` the
detected flags. A CPU without AVX2 + BMI2 gets a clear error at load time.

## API

```js
const abrotli = require('abrotli');          // CommonJS
import * as abrotli from 'abrotli';          // ESM (named exports, and a default export)
import { brotliCompress } from 'abrotli/promises';
```

Inputs everywhere accept `string` (UTF-8), `Buffer`, any `TypedArray`, `DataView` or `ArrayBuffer`.
Any other input type throws `TypeError` with `code === 'ERR_INVALID_ARG_TYPE'`. Outputs are `Buffer`s.

### Options

`options` is the same object `node:zlib` takes for Brotli:

- `params`: object mapping `constants.BROTLI_PARAM_*` (encoder) or `constants.BROTLI_DECODER_PARAM_*`
  (decoder) keys to numbers. Defaults: quality 11, lgwin 22, mode generic. An unknown key throws
  `RangeError` `ERR_BROTLI_INVALID_PARAM` ("`<key> is not a valid Brotli parameter`"). A value the
  library refuses throws `Error` `ERR_ZLIB_INITIALIZATION_FAILED` ("Initialization failed").
- `maxOutputLength` (one-shot calls only): a result larger than this throws/rejects `RangeError`
  `ERR_BUFFER_TOO_LARGE` ("Cannot create a Buffer larger than N bytes"). Default `buffer.kMaxLength`.
- `chunkSize` (>= 64, default 16 KiB; out of range throws `RangeError` `ERR_OUT_OF_RANGE`): output
  granularity of streams.
- `flush` / `finishFlush` (streams): `BROTLI_OPERATION_PROCESS` (default for `flush`),
  `BROTLI_OPERATION_FLUSH`, `BROTLI_OPERATION_FINISH` (default for `finishFlush`).

#### Quality 10 seeded search (on by default)

This package turns on abrotli's `BROTLI_PARAM_Q10_SEEDED_SEARCH` for every encoder, which the C
library leaves off. At quality 10, inside a match of 16 or more bytes, the match finder starts from
the length that match already guarantees and only looks for longer ones. On repetitive input such as
JSON this makes quality 10 about 1.2-1.3x faster, and the output about 0.1-0.3% larger; it is still a
standard Brotli stream that any decoder reads. It applies only to inputs of at most 2 MiB (one-shot
calls pass the input size; streams use the first chunk's size unless `BROTLI_PARAM_SIZE_HINT` is set),
and other qualities are not affected.

To opt out, for example to get the same bytes as the C library's default:

```js
const { brotliCompressSync, constants } = require('abrotli');
brotliCompressSync(input, {
  params: {
    [constants.BROTLI_PARAM_QUALITY]: 10,
    [constants.BROTLI_PARAM_Q10_SEEDED_SEARCH]: 0,
  },
});
```

The same `params` work for the callback, promise and stream APIs. Values other than 0 and 1 throw
`ERR_ZLIB_INITIALIZATION_FAILED`.

### One-shot

| Function | Returns |
|---|---|
| `brotliCompressSync(input, options?)` | `Buffer` |
| `brotliDecompressSync(input, options?)` | `Buffer` |
| `brotliCompress(input, [options,] callback(err, result))` | `undefined`; runs on the libuv threadpool |
| `brotliDecompress(input, [options,] callback(err, result))` | `undefined`; threadpool |
| `brotliCompressAsync(input, options?)` | `Promise<Buffer>`; threadpool |
| `brotliDecompressAsync(input, options?)` | `Promise<Buffer>`; threadpool |

`abrotli/promises` exports `brotliCompress(input, options?)` and `brotliDecompress(input, options?)`,
both returning promises (the same functions as `brotliCompressAsync` / `brotliDecompressAsync`).

Async calls keep a reference to the input and pin its backing store (as `node:zlib` does): do not
detach, transfer, or resize the input until the call completes (the memory stays valid if you do,
but the result is undefined; resizable/growable ArrayBuffers are copied up front).

### Streams

- `createBrotliCompress(options?)` returns a `BrotliCompress`, `createBrotliDecompress(options?)` a
  `BrotliDecompress`; both are `stream.Transform` subclasses and the classes are exported too.
- `stream.flush([kind,] [callback])`: emit everything buffered so far. `kind` defaults to
  `BROTLI_OPERATION_FLUSH`. After a flush, the bytes written so far form a decodable prefix.
- `stream.close([callback])`: same as `destroy()`, then `callback` on `'close'`.
- Each chunk is processed on the libuv threadpool, so streams never block the event loop.

### Errors (same shape as `node:zlib`)

| Condition | Class | `message` | `code` | `errno` |
|---|---|---|---|---|
| truncated compressed input | `Error` | `unexpected end of file` | `Z_BUF_ERROR` | `-5` |
| corrupt compressed input | `Error` | `Decompression failed` | `ERR_` + the decoder's error name, e.g. `ERR__ERROR_FORMAT_CL_SPACE` | decoder error code (negative), e.g. `-6` |
| `maxOutputLength` exceeded | `RangeError` | `Cannot create a Buffer larger than N bytes` | `ERR_BUFFER_TOO_LARGE` | |
| bad input type | `TypeError` | | `ERR_INVALID_ARG_TYPE` | |

Sync functions throw, callback functions pass the error as the first argument, promise functions
reject, streams emit `'error'`. As in `node:zlib`, invalid arguments (input type, options, params)
throw synchronously from the callback functions too; the promise functions reject instead.
Unlike `node:zlib`, whose callback functions quietly treat a `null` input as empty, abrotli rejects
`null` everywhere.

### Metadata

- `constants`: every `BROTLI_*` key of `zlib.constants`, with the same values, plus the encoder
  parameters that are newer than the Brotli release bundled with Node.js (`BROTLI_PARAM_STREAM_OFFSET` = 9,
  `BROTLI_PARAM_BASE64_MODE` = 10, `BROTLI_PARAM_MAX_BASE64_REGIONS` = 11, `BROTLI_PARAM_SIMD_HASHER` = 12,
  `BROTLI_PARAM_HASHER_OPT` = 13, `BROTLI_PARAM_MIN_BASE64_REGION_LEN` = 14), the
  `BROTLI_SIMD_HASHER_*` values, and abrotli's own `BROTLI_PARAM_Q10_SEEDED_SEARCH` = 256 (see
  [Quality 10 seeded search](#quality-10-seeded-search-on-by-default)).
- `isa`: `'avx2'` or `'avx512'`.
- `version`: the abrotli library version, e.g. `'1.2.0'`.
- `cpuFeatures`: `{ avx2, bmi1, bmi2, osYmm, avx512f, avx512bw, avx512vl, avx512dq, avx512vbmi, osZmm }` booleans.

## Implementation notes

- **Pure C Node-API + tiny V8 pin.** `node/src/addon.c` and `node/src/cpuid.c` use `node_api.h`
  directly (no `node-addon-api`), so the core bindings stay ABI-stable across Node.js major
  versions, with no npm dependencies. Input pinning lives in a separate tiny classic V8 addon
  (`node/src/pin.cc` -> `pin.node`): a fresh `npm install` compiles it against the installed Node
  headers automatically, and upgrading Node.js in place under an existing `node_modules` requires
  `npm rebuild`. The abrotli C sources are compiled into each variant addon;
  `node/tools/list-sources.js` gives `binding.gyp` the file list, since gyp cannot glob.
- **Inputs are not copied.** Buffers, typed arrays, DataViews and ArrayBuffers are read in place
  (resizable/growable ArrayBuffers are copied before async work). Async calls pin the V8
  `BackingStore` via `pin.node` until the threadpool work completes, matching `node:zlib`: do not
  detach, transfer, or resize the input until the call completes (the memory stays valid if you do,
  but the result is undefined).
- **Outputs.** Sync calls copy results of up to 32 MiB into a V8-owned buffer and free the native
  buffer at once, so the allocator reuses warm memory on the next call; larger results are handed
  over as external buffers without a copy. Measured on a 4 MiB decode, handing every result over as
  an external buffer cost about 1,000 page faults per call and made decoding about 12% slower than copying.
  Async calls and streams use external buffers above 1 KiB, so the event loop never does a large copy.
- **Memory accounting.** Stream encoders and decoders allocate through a counting allocator and
  report their memory to V8 (`napi_adjust_external_memory`), so abandoned streams are collected
  in time, as `node:zlib` does.
- **Teardown.** A stream object stays alive while one of its chunks is being processed; closing or
  destroying a stream mid-operation frees its state when the operation finishes. Terminating a
  worker with async work in flight is covered by the tests.
- **Errors.** Error classes, `code`, `errno` and messages were checked case by case against
  `node:zlib`. Like `node:zlib`, decoding ignores bytes after the end of the Brotli stream.

## Tests and benchmarks

```bash
npm test                                   # all node/test/*.test.* files
ABROTLI_ISA=avx512 npm test                # test the AVX-512 variant
npm run test:all-isa                       # once per variant this CPU supports
node node/bench/bench.js                   # abrotli vs node:zlib, both variants
```

The tests (33) cover round trips at every quality and interop with `node:zlib` in both directions,
modes and window sizes, every input type, callback / promise / 64 concurrent async calls, a 16 MiB
input, streams fed in 1-byte to 64 KiB chunks, `flush()`, a 32 MB back-pressured pipeline, every
error case against `node:zlib`, 4000 abandoned streams, ESM imports, and `worker_threads` (4
concurrent workers, repeated load/unload, and terminating a worker mid-compression).

## Benchmarks

`node node/bench/bench.js --full --async`, AMD Ryzen 7 9800X3D (Zen 5), Linux 7.0, GCC 15.2,
Node.js 24.18.0 (whose `node:zlib` bundles brotli 1.2.0). Single-threaded sync calls, median of
repeated runs, MB/s = 10^6 uncompressed bytes per second for both encode and decode. Decode rows
decode the same `node:zlib`-produced stream with both libraries. Ratio = compressed / original size.
Quality 10 rows use the package defaults, so seeded search is on; the 4 MiB payload is above its 2 MiB
limit, and the two smaller payloads are not repetitive enough for it to change much.

AVX2 build (the default):

| payload | op | q | abrotli MB/s | zlib MB/s | speedup | abrotli ratio | zlib ratio |
|---|---|---:|---:|---:|---:|---:|---:|
| small (1 KB JSON) | encode | 4 | 102.2 | 102.9 | 0.99 | 0.2192 | 0.2192 |
| | encode | 5 | 89.7 | 88.4 | 1.02 | 0.2144 | 0.2144 |
| | encode | 10 | 5.23 | 3.65 | 1.43 | 0.2106 | 0.2106 |
| | encode | 11 | 3.01 | 1.47 | 2.05 | 0.2067 | 0.2067 |
| | decode | 11 | 308.6 | 312.3 | 0.99 | | |
| medium (64 KB text) | encode | 4 | 97.2 | 98.6 | 0.99 | 0.3854 | 0.3854 |
| | encode | 5 | 68.4 | 66.8 | 1.02 | 0.3676 | 0.3676 |
| | encode | 10 | 6.36 | 4.02 | 1.58 | 0.3312 | 0.3342 |
| | encode | 11 | 2.26 | 1.47 | 1.54 | 0.3265 | 0.3265 |
| | decode | 11 | 700.1 | 682.5 | 1.03 | | |
| large (4 MiB text) | encode | 4 | 341.2 | 342.2 | 1.00 | 0.1019 | 0.1019 |
| | encode | 5 | 209.2 | 217.9 | 0.96 | 0.0964 | 0.0964 |
| | encode | 10 | 15.42 | 10.05 | 1.53 | 0.0884 | 0.0892 |
| | encode | 11 | 6.87 | 4.08 | 1.68 | 0.0870 | 0.0870 |
| | decode | 11 | 1376.5 | 1315.7 | 1.05 | | |
| medium, async | 8 concurrent `brotliCompressAsync` | 5 | 270.2 | 236.2 | 1.14 | | |

AVX-512 build (`ABROTLI_ISA=avx512`), same machine and run:

| payload | op | q | abrotli MB/s | zlib MB/s | speedup |
|---|---|---:|---:|---:|---:|
| small | encode | 10 / 11 | 5.13 / 2.92 | 3.67 / 1.49 | 1.40 / 1.97 |
| medium | encode | 10 / 11 | 6.19 / 2.13 | 4.06 / 1.48 | 1.52 / 1.44 |
| large | encode | 4 / 5 | 340.0 / 219.3 | 343.5 / 217.3 | 0.99 / 1.01 |
| large | encode | 10 / 11 | 15.23 / 6.57 | 10.06 / 4.14 | 1.51 / 1.59 |
| large | decode | 11 | 1321.1 | 1311.7 | 1.01 |
| medium, async | compress, 8 concurrent | 5 | 265.1 | 237.1 | 1.12 |

On this CPU the AVX-512 build is no faster than the AVX2 build (q11 on 4 MiB: 6.57 vs 6.87 MB/s), which
is why AVX2 is the default. These are single runs on one CPU; results on other CPUs, Intel ones in
particular, may differ. For the C library's multi-threaded results on more CPUs and corpora, see
[docs/bench/benchmarks.md](../docs/bench/benchmarks.md).
