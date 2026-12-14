# abrotli

abrotli is a performance fork of [Google's Brotli](https://github.com/google/brotli) for x86-64. It
adds AVX2 + BMI2 and AVX-512 code paths to the Brotli encoder and decoder and ships a Node.js
package with a `node:zlib`-compatible API.

abrotli reads and writes standard Brotli ([RFC 7932](https://datatracker.ietf.org/doc/html/rfc7932)):
its streams decode with any Brotli decoder, and it decodes any Brotli stream. The C API is upstream's
(`brotli/encode.h`, `brotli/decode.h`), so it can replace `libbrotli` in existing programs.

It is based on upstream `master` at commit `717514a` (Brotli 1.2.0) and is MIT licensed, like
upstream.

## What is different from upstream Brotli

- **Encoder, quality 10:** bit-exact AVX2 / structure-of-arrays speedups, plus a faster search
  (a quicker Zopfli cost-model calibration, a cache-friendly SIMD H12 hasher with batched AVX2
  rejection of hash candidates that cannot beat the current match, float block splitting), and an
  optional seeded search (`BROTLI_PARAM_Q10_SEEDED_SEARCH`: off in C, on in Node.js) that trades
  about 0.15% of size on JSON for about 1.2-1.3x more speed.
- **Encoder, quality 11:** AVX2 Zopfli dynamic programming over structure-of-arrays data, reuse of
  last-distance probe results across start candidates, and an AVX2 64-byte short-match scan.
- **Encoder, qualities 5-9:** AVX2 / AVX-512 tag matching in the hashers, and optional AVX-512
  encoder paths.
- **Decoder:** AVX2 + BMI2 baseline (BMI2 `bzhi` bit extraction, AVX2 match copies), with optional
  AVX-512 paths (64-byte copies, VBMI permutes for short repeating matches).
- **Windows / MSVC:** the SIMD code builds with MSVC as well as GCC and Clang (portable bit-scan
  helpers, `/arch:AVX2` and `/arch:AVX512` in CMake).
- **Node.js package:** a Node-API addon built from source on `npm install`, see [Node.js](#nodejs).

## Performance

Multi-threaded C library results against upstream `libbrotli`, on five CPUs (four AMD, Zen 3 to Zen 5,
and an Intel Core Ultra 7 270K Plus) with the Silesia corpus, a web-asset corpus and JSON corpora. The full tables, settings and method
are in [docs/bench/benchmarks.md](docs/bench/benchmarks.md).

| | abrotli vs `libbrotli` |
|---|---|
| Compression, quality 9 | 1.32-1.41x on Silesia; 0.90-1.03x on JSON |
| Compression, quality 10 | 1.38-1.56x on Silesia; 2.02-2.34x on JSON |
| Compression, quality 10 with seeded search (Node.js default) | 2.08-3.39x on JSON (+17% to +31% over plain quality 10, output 0.14-0.18% larger) |
| Compression, quality 11 | 1.50-1.71x on Silesia; 2.05-3.14x on JSON |
| Decompression | -1% to +52%; mostly +5% to +15% |
| Compressed size | quality 9: byte-identical; quality 11: within ±0.02%; quality 10: -1.7% to +0.4% |

The C library leaves seeded search off (`BROTLI_PARAM_Q10_SEEDED_SEARCH`, see
[c/include/brotli/encode.h](c/include/brotli/encode.h)); the Node.js package turns it on and lets
callers opt out.

In Node.js, against `node:zlib` (single-threaded): quality 10 and 11 compression is 1.4-2.1x
faster, and decompression and quality 4-5 compression are on par. See
[node/README.md](node/README.md#benchmarks).

## Requirements

- An x86-64 CPU and OS with the instruction sets required by the chosen build options:
  - `ABROTLI_ENABLE_AVX2=ON` (default): `AVX2`, `BMI1`, `BMI2`, and OS YMM/AVX state (`XCR0` bits 1–2; Intel Haswell, AMD Excavator / Zen or newer).
  - `ABROTLI_ENABLE_AVX512=ON`: adds `AVX512F`, `AVX512BW`, `AVX512VL`, `AVX512DQ`, OS ZMM state (`XCR0` bits 5–7), and on GCC/Clang `AVX512VBMI`.
- The C library checks these CPU and OS features at load time (`brotlicommon` is compiled without AVX flags): if a required feature is missing, it prints the missing features and the `-DABROTLI_ENABLE_AVX2=OFF` rebuild option to `stderr` and calls `abort()` instead of crashing later with `SIGILL`. Build with `-DABROTLI_ENABLE_AVX2=OFF` for a portable scalar build (it passes the test suite, without the SIMD speedups). The Node.js package checks the CPU in JavaScript at load time instead.
- Linux (GCC or Clang) is the tested platform. Windows x64 with MSVC is supported by the build files and passes an MSVC-mode syntax check, but has not yet been built with MSVC itself.

## Building the C library and CLI (CMake)

```bash
cmake -S . -B out -DCMAKE_BUILD_TYPE=Release
cmake --build out --config Release
ctest --test-dir out                 # round-trip and compatibility tests
cmake --install out --prefix ./installed
```

This builds `libbrotlicommon`, `libbrotlidec`, `libbrotlienc` (shared by default;
`-DBUILD_SHARED_LIBS=OFF` for static) and the `brotli` CLI.

| CMake option | Default | Effect |
|---|---|---|
| `ABROTLI_ENABLE_AVX2` | `ON` | AVX2 + BMI1/BMI2 (`-mavx2 -mbmi -mbmi2`; MSVC: `/arch:AVX2`) |
| `ABROTLI_ENABLE_AVX512` | `OFF` | adds AVX-512 F/BW/VL/DQ/VBMI (`-mavx512*`; MSVC: `/arch:AVX512`, which has no VBMI switch, so the VBMI decoder path is left out) |

On Windows, the same commands work from a Visual Studio developer prompt.

## Node.js

abrotli ships as a zero-dependency Node.js package: a pure C Node-API (N-API v8) addon that is built
from source by `node-gyp` when you install it from git, and that mirrors the Brotli API of
`node:zlib`, so most code can switch by changing the import.

```bash
npm install git+https://github.com/iaace-NA/abrotli.git
```

```js
const { brotliCompressSync, brotliDecompressSync, constants } = require('abrotli');
// ESM: import { brotliCompressSync } from 'abrotli';
// Promises: import { brotliCompress } from 'abrotli/promises';

const input = Buffer.from('hello '.repeat(1000));
const packed = brotliCompressSync(input, { params: { [constants.BROTLI_PARAM_QUALITY]: 11 } });
console.log(brotliDecompressSync(packed).equals(input)); // true
```

- **Platforms:** Linux x64 and Windows 10/11 x64, Node.js 16 or newer.
- **Build tools:** on Linux, GCC or Clang, `make` and Python 3. On Windows, Visual Studio 2019/2022
  with the "Desktop development with C++" workload, and Python 3.
- **API:** sync, callback and promise one-shot calls; `stream.Transform` streams
  (`createBrotliCompress` / `createBrotliDecompress`) with `flush()`; the `params`,
  `maxOutputLength`, `chunkSize`, `flush` and `finishFlush` options; the same error classes, codes
  and messages as `node:zlib`; TypeScript types; CommonJS and ESM entry points. Async calls and
  stream chunks run on the libuv threadpool, and the addon works in `worker_threads`.
- **Instruction sets:** one build produces `cpuid.node` (baseline x86-64; reads CPUID and XCR0),
  `abrotli_avx2.node` and `abrotli_avx512.node`. The AVX2 build is loaded by default, also on
  AVX-512 CPUs, where it measured as fast or slightly faster. `ABROTLI_ISA=avx512` selects the
  AVX-512 build. `require('abrotli').isa` reports the variant in use.

`npm test` runs the Node test suite (interop with `node:zlib` in both directions, streams, errors,
`worker_threads`), `npm run test:all-isa` runs it once per variant the CPU supports, and
`npm run bench` compares against `node:zlib`. The full API is in [node/README.md](node/README.md).

## Other bindings in this repository

These directories come from upstream and have not been adapted or tested for abrotli:

- `python/`, `setup.py`: the Python extension compiles this repository's C sources, but without
  AVX flags, so it gets the scalar code paths. `pip install brotli` installs upstream Brotli, not
  abrotli.
- `go/`: cgo bindings that link against an installed `libbrotli` through `pkg-config`; installing
  abrotli with CMake (above) makes them use abrotli.
- `java/`, `js/`, `csharp/`: upstream's independent decoder ports in those languages. They do not
  use the C code, so abrotli's changes do not affect them.
- `BUILD.bazel`, `MODULE.bazel`: upstream's Bazel build, without abrotli's AVX flags.

## Repository layout

| Path | Contents |
|---|---|
| `c/` | the C library (`common/`, `dec/`, `enc/`, public headers in `include/`) and the `brotli` CLI (`tools/`) |
| `node/`, `binding.gyp`, `package.json` | the Node.js package |
| `docs/bench/` | benchmark results and scripts |
| `tests/` | CMake round-trip / compatibility tests and test data |
| `python/`, `go/`, `java/`, `js/`, `csharp/` | bindings and ports inherited from upstream |

## Contributing

Pull requests are welcome at [github.com/iaace-NA/abrotli](https://github.com/iaace-NA/abrotli).
Changes to the C code should keep the output a valid Brotli stream, pass `ctest`, and, when they
touch the Node.js package, pass `npm run test:all-isa`. Problems in Brotli itself, as opposed to
abrotli's changes, belong upstream at [google/brotli](https://github.com/google/brotli).

## License

MIT, see [LICENSE](LICENSE). abrotli is derived from Brotli, copyright the Brotli Authors; abrotli's
changes are released under the same license.
