'use strict';
// Runs the test suite once per ISA variant this machine supports
// (ABROTLI_ISA=avx2, then avx512), cross-platform without a shell.
const { spawnSync } = require('child_process');
const path = require('path');

const root = path.join(__dirname, '..', '..');
const cpuid = require(path.join(root, 'build', 'Release', 'cpuid.node'));
let failed = false;
for (const isa of ['avx2', 'avx512']) {
  if (!cpuid[isa]) {
    console.log(`# skipping ${isa}: not supported by this CPU/OS`);
    continue;
  }
  console.log(`# ABROTLI_ISA=${isa}`);
  const r = spawnSync(process.execPath, [path.join(__dirname, 'run-tests.js')], {
    cwd: root,
    stdio: 'inherit',
    env: { ...process.env, ABROTLI_ISA: isa },
  });
  if (r.status !== 0) failed = true;
}
process.exitCode = failed ? 1 : 0;
