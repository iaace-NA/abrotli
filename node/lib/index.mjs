// ESM entry: named exports plus a default export of the CommonJS module.
import abrotli from './index.js';

export const {
  brotliCompressSync,
  brotliDecompressSync,
  brotliCompress,
  brotliDecompress,
  brotliCompressAsync,
  brotliDecompressAsync,
  createBrotliCompress,
  createBrotliDecompress,
  BrotliCompress,
  BrotliDecompress,
  constants,
  isa,
  version,
  cpuFeatures,
} = abrotli;

export default abrotli;
