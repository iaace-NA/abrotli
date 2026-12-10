'use strict';
// Runs node/test/*.test.{js,mjs} with node:test. Works on Node 18+ and on
// Windows (no shell globs; `node --test <dir>` is not portable across versions).
const { spawnSync } = require('child_process');
const fs = require('fs');
const path = require('path');

const dir = path.join(__dirname, '..', 'test');
const files = fs.readdirSync(dir)
  .filter((f) => /\.test\.(c?js|mjs)$/.test(f))
  .sort()
  .map((f) => path.join(dir, f));
const r = spawnSync(process.execPath, ['--test', ...process.argv.slice(2), ...files], {
  stdio: 'inherit',
});
process.exitCode = r.status === null ? 1 : r.status;
