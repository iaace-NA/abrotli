'use strict';
// Promise-returning one-shot API: `require('abrotli/promises')`.
const { brotliCompressAsync, brotliDecompressAsync } = require('./index.js');

module.exports = {
  brotliCompress: brotliCompressAsync,
  brotliDecompress: brotliDecompressAsync,
};
