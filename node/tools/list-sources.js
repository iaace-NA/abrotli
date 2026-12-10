'use strict';
// Prints the abrotli C library sources for binding.gyp (gyp has no globbing).
// Paths are relative to the repository root, where binding.gyp lives, and use
// forward slashes on every platform.
const fs = require('fs');
const path = require('path');

const root = path.join(__dirname, '..', '..');
const out = [];
for (const dir of ['c/common', 'c/dec', 'c/enc']) {
  for (const name of fs.readdirSync(path.join(root, dir)).sort()) {
    if (name.endsWith('.c')) out.push(`${dir}/${name}`);
  }
}
process.stdout.write(out.join('\n') + '\n');
