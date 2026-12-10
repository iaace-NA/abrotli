<p align="center">
  <img src="https://github.com/google/brotli/actions/workflows/build_test.yml/badge.svg" alt="GitHub Actions Build Status" href="https://github.com/google/brotli/actions?query=branch%3Amaster">
  <img src="https://oss-fuzz-build-logs.storage.googleapis.com/badges/brotli.svg" alt="Fuzzing Status" href="https://oss-fuzz-build-logs.storage.googleapis.com/index.html#brotli">
</p>
<p align="center"><img src="https://brotli.org/brotli.svg" alt="Brotli" width="64"></p>

### Introduction

Brotli is a generic-purpose lossless compression algorithm that compresses data
using a combination of a modern variant of the LZ77 algorithm, Huffman coding
and 2nd order context modeling, with a compression ratio comparable to the best
currently available general-purpose compression methods. It is similar in speed
with deflate but offers more dense compression.

The specification of the Brotli Compressed Data Format is defined in
[RFC 7932](https://datatracker.ietf.org/doc/html/rfc7932).

Brotli is open-sourced under the MIT License, see the LICENSE file.

> **Please note:** brotli is a "stream" format; it does not contain
> meta-information, like checksums or uncompressed data length. It is possible
> to modify "raw" ranges of the compressed stream and the decoder will not
> notice that.

### Installation

In most Linux distributions, installing `brotli` is just a matter of using
the package management system. For example in Debian-based distributions:
`apt install brotli` will install `brotli`. On MacOS, you can use
[Homebrew](https://brew.sh/): `brew install brotli`.

[![brotli packaging status](https://repology.org/badge/vertical-allrepos/brotli.svg?exclude_unsupported=1&columns=3&exclude_sources=modules,site&header=brotli%20packaging%20status)](https://repology.org/project/brotli/versions)

Of course you can also build brotli from sources.

### Build instructions

#### Vcpkg

You can download and install brotli using the
[vcpkg](https://github.com/Microsoft/vcpkg/) dependency manager:

    git clone https://github.com/Microsoft/vcpkg.git
    cd vcpkg
    ./bootstrap-vcpkg.sh
    ./vcpkg integrate install
    ./vcpkg install brotli

The brotli port in vcpkg is kept up to date by Microsoft team members and
community contributors. If the version is out of date, please [create an issue
or pull request](https://github.com/Microsoft/vcpkg) on the vcpkg repository.

#### Node.js (abrotli native addon)

abrotli ships as a zero-dependency Node.js package: a pure C Node-API (N-API v8)
addon that is built from source by `node-gyp` when you install it from git, and
that mirrors the Brotli API of `node:zlib`, so most code can switch by changing
the import.

    npm install git+https://github.com/iaace-NA/abrotli.git

```js
const { brotliCompressSync, brotliDecompressSync, constants } = require('abrotli');
// ESM: import { brotliCompressSync } from 'abrotli';
// Promises: import { brotliCompress } from 'abrotli/promises';

const input = Buffer.from('hello '.repeat(1000));
const packed = brotliCompressSync(input, { params: { [constants.BROTLI_PARAM_QUALITY]: 11 } });
console.log(brotliDecompressSync(packed).equals(input)); // true
```

- **Platforms:** Linux x64 and Windows 10/11 x64, Node.js 16 or newer, on a CPU
  with AVX2 + BMI1 + BMI2. Linux is built and tested; the Windows sources pass
  an MSVC-mode syntax check (clang-cl) but have not yet been built with MSVC.
- **Build tools:** on Linux, GCC or Clang, `make` and Python 3. On Windows,
  Visual Studio 2019/2022 with the "Desktop development with C++" workload, and
  Python 3.
- **API:** sync, callback and promise one-shot calls; `stream.Transform`
  streams (`createBrotliCompress` / `createBrotliDecompress`) with `flush()`;
  `params`, `maxOutputLength`, `chunkSize`, `flush` / `finishFlush` options;
  the same error classes, codes and messages as `node:zlib`; TypeScript types;
  CommonJS and ESM entry points. Async calls and stream chunks run on the libuv
  threadpool, and the addon is safe to use from `worker_threads`.
- **ISA variants:** one `node-gyp rebuild` produces `cpuid.node` (baseline
  x86-64, reads CPUID and XCR0), `abrotli_avx2.node` and
  `abrotli_avx512.node`. The AVX2 build is loaded by default, also on AVX-512
  CPUs, where it measured as fast or slightly faster;
  `ABROTLI_ISA=avx512` selects the AVX-512 build. `require('abrotli').isa`
  reports the variant in use.
- **Speed vs `node:zlib`** (Ryzen 7 9800X3D, Node.js 24, which bundles brotli
  1.2.0): quality 10 and 11 compression 1.3-1.6x faster, decompression and
  quality 4/5 compression on par (0.94-1.05x), async compression with 8
  concurrent calls 1.13x faster. Full tables in
  [node/README.md](node/README.md#benchmarks).

`npm test` runs the Node test suite (interop with `node:zlib` in both
directions, streams, errors, `worker_threads`); `npm run test:all-isa` runs it
once per variant the CPU supports; `npm run bench` compares against `node:zlib`.
See [node/README.md](node/README.md) for the full API.

#### Bazel

See [Bazel](https://www.bazel.build/)

#### CMake

The basic commands to build and install brotli are:

    $ mkdir out && cd out
    $ cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=./installed ..
    $ cmake --build . --config Release --target install

You can use other [CMake](https://cmake.org/) configuration.

abrotli's SIMD code paths are chosen at compile time. `-DABROTLI_ENABLE_AVX2=ON`
(the default) builds for AVX2 + BMI1/BMI2, and `-DABROTLI_ENABLE_AVX512=ON` adds
AVX-512 (F/BW/VL/DQ, plus VBMI with GCC/Clang). Both options also work with
MSVC on Windows x64, where they map to `/arch:AVX2` or `/arch:AVX512` (MSVC has
no VBMI switch, so the VBMI decoder path is left out there).

#### Python

To install the latest release of the Python module, run the following:

    $ pip install brotli

To install the tip-of-the-tree version, run:

    $ pip install --upgrade git+https://github.com/google/brotli

See the [Python readme](python/README.md) for more details on installing
from source, development, and testing.

### Contributing

We glad to answer/library related questions in
[brotli mailing list](https://groups.google.com/g/brotli).

Regular issues / feature requests should be reported in
[issue tracker](https://github.com/google/brotli/issues).

For reporting vulnerability please read [SECURITY](SECURITY.md).

For contributing changes please read [CONTRIBUTING](CONTRIBUTING.md).

### Benchmarks
* [Squash Compression Benchmark](https://quixdb.github.io/squash-benchmark/) / [Unstable Squash Compression Benchmark](https://quixdb.github.io/squash-benchmark/unstable/)
* [Large Text Compression Benchmark](https://mattmahoney.net/dc/text.html)
* [Lzturbo Benchmark](https://sites.google.com/site/powturbo/home/benchmark)

### Related projects
> **Disclaimer:** Brotli authors take no responsibility for the third party projects mentioned in this section.

Independent [decoder](https://github.com/madler/brotli) implementation
by Mark Adler, based entirely on format specification.

JavaScript port of brotli [decoder](https://github.com/devongovett/brotli.js).
Could be used directly via `npm install brotli`

Hand ported [decoder / encoder](https://github.com/dominikhlbg/BrotliHaxe)
in haxe by Dominik Homberger.
Output source code: JavaScript, PHP, Python, Java and C#

7Zip [plugin](https://github.com/mcmilk/7-Zip-Zstd)

Dart compression framework with
[fast FFI-based Brotli implementation](https://pub.dev/documentation/es_compression/latest/brotli/)
with ready-to-use prebuilt binaries for Win/Linux/Mac
