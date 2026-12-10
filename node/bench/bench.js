"use strict";

// Benchmark script for the abrotli Node.js addon against node:zlib. By default
// it re-runs itself once per ISA variant (ABROTLI_ISA) as a child process.
// Node.js built-ins only; see USAGE for the options.

const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const cp = require("node:child_process");

const TESTDATA = path.join(__dirname, "..", "..", "tests", "testdata");
const ISAS = ["avx2", "avx512"];
const MB = 1e6;
// Matches the error thrown when ABROTLI_ISA forces a variant the CPU lacks.
const ISA_MISSING = /avx.?512|zmm|\bisa\b/i;

const USAGE = [
  "usage: node node/bench/bench.js [options]",
  "",
  "  --isa=avx2|avx512  benchmark only that ISA variant (default: both, via child processes)",
  "  --time=SECONDS     minimum seconds per case, at least 3 timed runs (default 1.0)",
  "  --full             also benchmark quality 10 and 11 on the large payload",
  "  --json             print one JSON object per case instead of tables",
  "  --async            also benchmark brotliCompressAsync (8 concurrent, medium, q5)",
  "  --child            internal: run as the child of an ISA-dispatching parent",
].join("\n");

function parseArgs(argv) {
  const o = { child: false, full: false, json: false, async: false, isa: null, time: 1.0, help: false };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--child") o.child = true;
    else if (a === "--full") o.full = true;
    else if (a === "--json") o.json = true;
    else if (a === "--async") o.async = true;
    else if (a === "--help" || a === "-h") o.help = true;
    else if (a.startsWith("--isa=")) o.isa = a.slice("--isa=".length);
    else if (a.startsWith("--time=")) o.time = Number(a.slice("--time=".length));
    else if (a === "--time" && i + 1 < argv.length) o.time = Number(argv[++i]);
    else if (a.startsWith("-")) {
      console.error(`bench: unknown option: ${a}\n${USAGE}`);
      process.exit(2);
    }
  }
  if (!Number.isFinite(o.time) || o.time <= 0) {
    console.error("bench: --time must be a positive number");
    process.exit(2);
  }
  if (o.isa !== null && !ISAS.includes(o.isa)) {
    console.error(`bench: --isa must be one of: ${ISAS.join(", ")}`);
    process.exit(2);
  }
  return o;
}

// Fixed-seed PRNG (mulberry32) so generated payloads are reproducible.
function mulberry32(seed) {
  let a = seed >>> 0;
  return function () {
    a = (a + 0x6d2b79f5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

const WORDS = (
  "the quick brown fox jumps over a lazy dog abrotli brotli compress " +
  "node native addon simd avx vector dictionary window quality context benchmark"
).split(" ");

function genWords(rand, bytes) {
  const parts = [];
  let len = 0;
  let i = 0;
  while (len < bytes) {
    const w = WORDS[(rand() * WORDS.length) | 0];
    const sep = len === 0 ? "" : i++ % 12 === 11 ? "\n" : " ";
    parts.push(sep + w);
    len += sep.length + w.length;
  }
  return Buffer.from(parts.join(""), "utf8");
}

// ~1 KB of JSON-like text.
function genSmall(rand) {
  const parts = [];
  let len = 2;
  for (let i = 0; len < 1024; i++) {
    const s = JSON.stringify({
      id: i, name: "widget-" + ((rand() * 1e6) | 0), score: Number((rand() * 100).toFixed(4)),
      tags: ["alpha", "beta", "gamma"], active: rand() < 0.5,
    });
    parts.push(s);
    len += s.length + 1;
  }
  return Buffer.from("[" + parts.join(",") + "]\n");
}

// ~64 KB of text: alice29.txt when present, else generated words.
function genMedium(rand) {
  try {
    const b = fs.readFileSync(path.join(TESTDATA, "alice29.txt"));
    return b.length > 64 * 1024 ? b.subarray(0, 64 * 1024) : b;
  } catch {
    return genWords(rand, 64 * 1024);
  }
}

// ~4 MiB: tests/testdata/*.txt concatenated and repeated, else generated.
function genLarge(rand) {
  const target = 4 * 1024 * 1024;
  try {
    const files = fs.readdirSync(TESTDATA).filter((f) => f.endsWith(".txt")).sort();
    if (files.length) {
      const chunks = [];
      let len = 0;
      while (len < target) {
        const before = len;
        for (const f of files) {
          const b = fs.readFileSync(path.join(TESTDATA, f));
          chunks.push(b);
          len += b.length;
        }
        if (len === before) break; // nothing readable; avoid an infinite loop
      }
      return Buffer.concat(chunks).subarray(0, target);
    }
  } catch {
    // no test data available; fall back to generated words
  }
  return genWords(rand, target);
}

function medianNs(dts) {
  const a = dts.slice().sort((x, y) => x - y);
  const n = a.length;
  return n % 2 ? a[(n - 1) >> 1] : (a[n / 2 - 1] + a[n / 2]) / 2;
}

// Warm up with one run, then repeat until at least `seconds` have elapsed and
// at least 3 timed runs exist. Returns the median run time (ns) and the last
// output of fn. Works for sync and async functions alike.
async function runTimed(fn, seconds) {
  let out = await fn();
  const dts = [];
  let elapsed = 0;
  do {
    const t0 = process.hrtime.bigint();
    out = await fn();
    const dt = Number(process.hrtime.bigint() - t0);
    dts.push(dt);
    elapsed += dt;
  } while (elapsed < seconds * 1e9 || dts.length < 3);
  return { ns: medianNs(dts), out };
}

const mbps = (bytes, ns) => bytes / MB / (ns / 1e9);
const r2 = (x) => Number(x.toFixed(2));
const r4 = (x) => Number(x.toFixed(4));
const fmt = (widths, cells) => widths.map((w, i) => String(cells[i]).padEnd(w)).join("");

async function childMain(abrotli, o) {
  const zlib = require("node:zlib");
  const isa = abrotli.isa || process.env.ABROTLI_ISA || "?";
  const AQ = abrotli.constants.BROTLI_PARAM_QUALITY;
  const ZQ = zlib.constants.BROTLI_PARAM_QUALITY;
  const aEnc = (q) => (buf) => abrotli.brotliCompressSync(buf, { params: { [AQ]: q } });
  const zEnc = (q) => (buf) => zlib.brotliCompressSync(buf, { params: { [ZQ]: q } });
  const aDec = (buf) => abrotli.brotliDecompressSync(buf);
  const zDec = (buf) => zlib.brotliDecompressSync(buf);

  let bad = false;
  const mismatch = (payload, op, quality) => {
    bad = true;
    if (o.json) console.log(JSON.stringify({ isa, mismatch: true, payload, op, quality }));
    else console.log(`MISMATCH payload=${payload} op=${op} quality=${quality}`);
  };

  if (!o.json) {
    const cpu = (os.cpus()[0] || {}).model || "unknown";
    console.log("# abrotli benchmark");
    console.log(
      `# isa=${isa} version=${abrotli.version} node=${process.versions.node} cpu="${cpu}"`
    );
  }

  const payloads = [
    { name: "small", buf: genSmall(mulberry32(0x5eed0001)) },
    { name: "medium", buf: genMedium(mulberry32(0x5eed0002)) },
    { name: "large", buf: genLarge(mulberry32(0x5eed0003)) },
  ];

  const mkRow = (payload, op, quality, bytes, aRes, zRes, aLen, zLen) => {
    const a = mbps(bytes, aRes.ns);
    const z = mbps(bytes, zRes.ns);
    return {
      isa, payload, op, quality,
      abrotliMBps: r2(a), zlibMBps: r2(z), speedup: r2(a / z),
      abrotliRatio: r4(aLen / bytes), zlibRatio: r4(zLen / bytes),
    };
  };

  const COLS = [8, 8, 13, 12, 8, 14, 0];
  for (const p of payloads) {
    const bytes = p.buf.length;
    const qs = p.name === "large" && !o.full ? [4, 5] : [4, 5, 10, 11];
    const bestQ = qs[qs.length - 1];
    let bestA = null;
    let bestZ = null;
    const rows = [];
    for (const q of qs) {
      const aRes = await runTimed(() => aEnc(q)(p.buf), o.time);
      const zRes = await runTimed(() => zEnc(q)(p.buf), o.time);
      // Once per case: abrotli output must decode with zlib (and vice versa).
      if (!zDec(aRes.out).equals(p.buf) || !aDec(zRes.out).equals(p.buf)) {
        mismatch(p.name, "encode", q);
      }
      if (q === bestQ) {
        bestA = aRes.out;
        bestZ = zRes.out;
      }
      rows.push(mkRow(p.name, "encode", q, bytes, aRes, zRes, aRes.out.length, zRes.out.length));
    }
    // Decode: both libraries decode the same stream (node:zlib's, i.e. stock
    // libbrotli, at the best quality benchmarked) so the timings compare.
    const aRes = await runTimed(() => aDec(bestZ), o.time);
    const zRes = await runTimed(() => zDec(bestZ), o.time);
    if (!aRes.out.equals(p.buf) || !zRes.out.equals(p.buf)) mismatch(p.name, "decode", bestQ);
    rows.push(mkRow(p.name, "decode", bestQ, bytes, aRes, zRes, bestA.length, bestZ.length));

    if (o.json) {
      for (const row of rows) console.log(JSON.stringify(row));
    } else {
      console.log("");
      console.log(`payload: ${p.name} (${bytes} bytes)`);
      console.log(fmt(COLS, ["op", "quality", "abrotli MB/s", "zlib MB/s", "speedup", "abrotli ratio", "zlib ratio"]));
      for (const row of rows) {
        console.log(fmt(COLS, [row.op, row.quality, row.abrotliMBps, row.zlibMBps, row.speedup, row.abrotliRatio, row.zlibRatio]));
      }
    }
  }

  if (o.async) {
    const p = payloads[1]; // medium
    const q = 5;
    const CONC = 8;
    const aCompress = (buf) => abrotli.brotliCompressAsync(buf, { params: { [AQ]: q } });
    const zCompress = (buf) =>
      new Promise((resolve, reject) => {
        zlib.brotliCompress(buf, { params: { [ZQ]: q } }, (err, res) =>
          err ? reject(err) : resolve(res)
        );
      });
    const batch = (compress) => () => Promise.all(Array.from({ length: CONC }, () => compress(p.buf)));
    const aRes = await runTimed(batch(aCompress), o.time);
    const zRes = await runTimed(batch(zCompress), o.time);
    if (!(await zDec(await aCompress(p.buf))).equals(p.buf)) mismatch("medium", "compressAsync", q);
    const total = CONC * p.buf.length;
    const a = mbps(total, aRes.ns);
    const z = mbps(total, zRes.ns);
    const row = {
      isa, payload: "medium", op: "compressAsync", quality: q,
      abrotliMBps: r2(a), zlibMBps: r2(z), speedup: r2(a / z),
      abrotliRatio: null, zlibRatio: null,
    };
    if (o.json) console.log(JSON.stringify(row));
    else {
      const ACOLS = [16, 13, 12, 0];
      console.log("");
      console.log(`payload: medium async (quality ${q}, ${CONC} concurrent calls)`);
      console.log(fmt(ACOLS, ["op", "abrotli MB/s", "zlib MB/s", "speedup"]));
      console.log(fmt(ACOLS, [row.op, row.abrotliMBps, row.zlibMBps, row.speedup]));
    }
  }

  if (bad) process.exitCode = 1;
}

const argv = process.argv.slice(2);
const opts = parseArgs(argv);

if (opts.help) {
  console.log(USAGE);
} else if (opts.child) {
  let abrotli;
  try {
    abrotli = require("../..");
  } catch (err) {
    if (ISA_MISSING.test(String(err && err.message))) {
      console.log(`skipped ${process.env.ABROTLI_ISA || "unknown"}: ${err && err.message}`);
      process.exit(3); // parent treats this as "CPU lacks the variant; continue"
    }
    throw err;
  }
  childMain(abrotli, opts).catch((err) => {
    console.error(err);
    process.exit(1);
  });
} else {
  // Forward everything except the parent's own dispatch options, so children
  // see --time/--full/--json/--async etc. exactly as given.
  const forwarded = argv.filter((a) => a !== "--child" && !a.startsWith("--isa="));
  for (const isa of opts.isa ? [opts.isa] : ISAS) {
    const r = cp.spawnSync(process.execPath, [__filename, "--child", ...forwarded], {
      env: { ...process.env, ABROTLI_ISA: isa },
      stdio: "inherit",
    });
    if (r.error) {
      console.error(`bench: failed to spawn child: ${r.error.message}`);
      process.exit(1);
    }
    if (r.status === 3) continue; // variant unavailable; the child already said why
    if (r.status !== 0) process.exit(r.status === null ? 1 : r.status);
  }
}
