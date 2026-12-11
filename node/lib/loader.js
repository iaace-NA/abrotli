'use strict';
// Picks the abrotli addon variant (AVX2 or AVX-512) for this CPU and OS.
//
// cpuid.node is compiled for baseline x86-64, so it loads anywhere; it checks
// CPUID and XCR0 (OS support for YMM/ZMM state).
//
// The AVX2 build is the default even on AVX-512 CPUs: on a Zen 5 test machine
// it was as fast or slightly faster (e.g. q11 encode 6.2 vs 5.8 MB/s). Set
// ABROTLI_ISA=avx512 to use the AVX-512 build (refused if the CPU or OS lacks
// it), or ABROTLI_ISA=avx2 to make the default explicit.

const fs = require('fs');
const path = require('path');

const ISAS = ['avx2', 'avx512'];
const buildDir = path.join(__dirname, '..', '..', 'build');

function addonPath(name) {
  for (const config of ['Release', 'Debug']) {
    const p = path.join(buildDir, config, `${name}.node`);
    if (fs.existsSync(p)) return p;
  }
  throw new Error(
    `abrotli: ${name}.node is not built. Run \`npx node-gyp rebuild\` in ` +
    `${path.join(__dirname, '..', '..')} (needs a C compiler and Python 3).`);
}

function describe(features) {
  return Object.entries(features)
    .map(([k, v]) => `${k}=${v ? 1 : 0}`)
    .join(' ');
}

function selectIsa(cpuid) {
  const forced = process.env.ABROTLI_ISA;
  if (forced !== undefined && forced !== '') {
    if (!ISAS.includes(forced)) {
      throw new Error(
        `abrotli: ABROTLI_ISA must be one of ${ISAS.join(', ')} (got "${forced}")`);
    }
    if (!cpuid[forced]) {
      throw new Error(
        `abrotli: ABROTLI_ISA=${forced} but this CPU or OS does not support ` +
        `it (${describe(cpuid.features)})`);
    }
    return forced;
  }
  if (cpuid.avx2) return 'avx2';
  throw new Error(
    'abrotli: this CPU or OS lacks AVX2 + BMI1 + BMI2 with OS AVX state ' +
    `support, which abrotli requires (${describe(cpuid.features)})`);
}

if (process.arch !== 'x64') {
  throw new Error(`abrotli: only x64 is supported (process.arch is ${process.arch})`);
}

const cpuid = require(addonPath('cpuid'));
const pin = require(addonPath('pin'));
const isa = selectIsa(cpuid);
const binding = require(addonPath(`abrotli_${isa}`));

if (binding.isa !== isa) {
  throw new Error(`abrotli: loaded abrotli_${isa}.node but it reports "${binding.isa}"`);
}

module.exports = {
  binding,
  pin,
  isa,
  cpuFeatures: Object.freeze({ ...cpuid.features }),
};
