#!/usr/bin/env python3
"""Regenerate the result tables of docs/bench/benchmarks.md from the per-host TSVs.

Usage: gen_benchmarks_md.py <docs/bench dir>

Rewrites everything from "## Compressed Size Parity" to the end of benchmarks.md and keeps the text
above it (title, method, machines, corpora). The GPU column of the compression summary is carried over
from the current file, since it comes from vbrotli, not from these TSVs.

Rules (matching the published tables):
- Compression MB/s per (host, engine, corpus, q, threads) = best of the default- and tuned-malloc runs.
- Decompression MB/s = default (stock) malloc run; if <engine>_default_run1_summary.tsv exists (a second
  run of the same decoder code), the best of the two.
- "Best MT" = highest value over the thread counts; ties go to the lower thread count.
- If <engine>_seeded_{default,tuned}_summary.tsv exist (quality 10 with BROTLI_PARAM_Q10_SEEDED_SEARCH=1,
  from SEEDED=1 run_abrotli_host.sh), a "seeded search" section compares them with the default rows.
"""
import csv
import os
import re
import sys

HOSTS = [
    ("9800x3d", "Ryzen 7 9800X3D", ["avx2", "avx512"]),
    ("9950x3d", "Ryzen 9 9950X3D", ["avx2", "avx512"]),
    ("ai-max-395", "Ryzen AI Max+ 395", ["avx2", "avx512"]),
    ("5950x", "Ryzen 9 5950X", ["avx2"]),
    ("ultra7-270k-plus", "Core Ultra 7 270K Plus", ["avx2"]),
]
CORPORA = ["silesia", "web", "match-v4", "match-v5", "json-batch", "match-v5-new"]
SUMMARY_CORPORA = ["silesia", "json-batch", "match-v5-new"]
QS = [9, 10, 11]


def read_tsv(path):
    if not os.path.exists(path):
        return []
    with open(path) as f:
        return list(csv.DictReader(f, delimiter="\t"))


def load(bench_dir):
    """comp[(host, eng, corpus, q, t)] = MB/s, decomp[...] = MB/s, size[(host, eng, corpus, q)] = bytes."""
    comp, decomp, size, threads = {}, {}, {}, {}
    for host, _, engines in HOSTS:
        for eng in ["libbrotli"] + engines:
            for kind in ("default", "tuned"):
                for r in read_tsv(f"{bench_dir}/cpu-{host}/{eng}_{kind}_summary.tsv"):
                    k = (host, eng, r["corpus"], int(r["quality"]), int(r["threads"]))
                    v = float(r["comp_MBps"])
                    comp[k] = max(comp.get(k, 0.0), v)
                    if kind == "default":
                        decomp[k] = max(decomp.get(k, 0.0), float(r["decomp_MBps"]))
                        size[k[:4]] = int(r["comp_bytes"])
                        threads.setdefault(host, set()).add(int(r["threads"]))
    # Optional second stock-malloc run of the same code: decompression takes the best of the two.
    for host, _, engines in HOSTS:
        for eng in engines:
            for r in read_tsv(f"{bench_dir}/cpu-{host}/{eng}_default_run1_summary.tsv"):
                k = (host, eng, r["corpus"], int(r["quality"]), int(r["threads"]))
                decomp[k] = max(decomp.get(k, 0.0), float(r["decomp_MBps"]))
    return comp, decomp, size, {h: sorted(t) for h, t in threads.items()}


def load_seeded(bench_dir):
    comp, size = {}, {}
    for host, _, engines in HOSTS:
        for eng in engines:
            for kind in ("default", "tuned"):
                for r in read_tsv(f"{bench_dir}/cpu-{host}/{eng}_seeded_{kind}_summary.tsv"):
                    k = (host, eng, r["corpus"], int(r["quality"]), int(r["threads"]))
                    comp[k] = max(comp.get(k, 0.0), float(r["comp_MBps"]))
                    if kind == "default":
                        size[k[:4]] = int(r["comp_bytes"])
    return comp, size


def best(d, host, eng, corpus, q, ts):
    vals = [(d[(host, eng, corpus, q, t)], t) for t in ts if (host, eng, corpus, q, t) in d]
    if not vals:
        return None
    top = max(v for v, _ in vals)
    return top, min(t for v, t in vals if v == top)


def gpu_column(md_text):
    """(corpus, q) -> GPU cell text from the existing compression summary."""
    out = {}
    sec = md_text.split("## Compression: Best Multi-Thread Summary", 1)[1].split("\n## ", 1)[0]
    for line in sec.splitlines():
        m = re.match(r"\| [^|]+ \| `([^`]+)` \| q(\d+) \|.*\| ([^|]+) \|$", line)
        if m:
            out[(m.group(1), int(m.group(2)))] = m.group(3).strip()
    return out


def main():
    bench_dir = sys.argv[1]
    md_path = f"{bench_dir}/benchmarks.md"
    md = open(md_path).read()
    head = md.split("## Compressed Size Parity", 1)[0]
    gpu = gpu_column(md)
    comp, decomp, size, threads = load(bench_dir)
    L = []

    ref_host = HOSTS[0][0]
    L.append("## Compressed Size Parity (`abrotli` vs `libbrotli`)\n")
    L.append("| corpus | q | `libbrotli` (bytes) | `abrotli` (bytes) | delta vs `libbrotli` |")
    L.append("|---|---:|---:|---:|---:|")
    for c in CORPORA:
        for q in QS:
            lb = size[(ref_host, "libbrotli", c, q)]
            ab = size[(ref_host, "avx2", c, q)]
            L.append(f"| `{c}` | q{q} | {lb:,} | {ab:,} | {100.0 * (ab - lb) / lb:+.4f}% |")
    L.append("")

    L.append("## Compression: Best Multi-Thread Summary (`8T+`)\n")
    L.append("| host | corpus | q | `libbrotli` Best MT | `abrotli` AVX2 Best MT | "
             "`abrotli` AVX-512 Best MT | GPU (`vbrotli` RX 9060 XT / 8060S) |")
    L.append("|---|---|---:|---:|---:|---:|---:|")
    for host, name, engines in HOSTS:
        ts = threads[host]
        for c in SUMMARY_CORPORA:
            for q in QS:
                lv, lt = best(comp, host, "libbrotli", c, q, ts)
                cells = [f"{lv:.1f} @{lt}T"]
                for eng in ("avx2", "avx512"):
                    if eng in engines:
                        v, t = best(comp, host, eng, c, q, ts)
                        cells.append(f"{v:.1f} @{t}T ({v / lv:.2f}x)")
                    else:
                        cells.append("—")
                L.append(f"| {name} | `{c}` | q{q} | " + " | ".join(cells) + f" | {gpu.get((c, q), '—')} |")
    L.append("")

    scomp, ssize = load_seeded(bench_dir)
    if scomp:
        L.append("## Quality 10 with seeded search (`BROTLI_PARAM_Q10_SEEDED_SEARCH` = 1)\n")
        L.append("An abrotli-specific encoder parameter: off by default in the C library (all other tables), on by "
                 "default in the Node.js package. Inside a match of 16+ bytes the match finder starts from the "
                 "length that match already guarantees and only looks for longer ones. It applies to inputs of "
                 "at most 2 MiB, so `silesia` (every file larger) is unchanged. Measured through the streaming API "
                 "with the size hint set to the input size; with the parameter at 0 that path gives the same "
                 "bytes and speed as `BrotliEncoderCompress`. Default and seeded MB/s are compared at the same "
                 "thread count, the one where the seeded run was fastest.\n")
        L.append("| corpus | `libbrotli` q10 (bytes) | `abrotli` q10 default (bytes) | `abrotli` q10 seeded (bytes) | "
                 "seeded vs `libbrotli` | seeded vs default |")
        L.append("|---|---:|---:|---:|---:|---:|")
        for c in CORPORA:
            lb = size[(ref_host, "libbrotli", c, 10)]
            ab = size[(ref_host, "avx2", c, 10)]
            sb = ssize[(ref_host, "avx2", c, 10)]
            L.append(f"| `{c}` | {lb:,} | {ab:,} | {sb:,} | {100.0 * (sb - lb) / lb:+.3f}% | "
                     f"{100.0 * (sb - ab) / ab:+.3f}% |")
        L.append("")
        L.append("| host | corpus | `libbrotli` Best MT | `abrotli` AVX2 default → seeded | "
                 "`abrotli` AVX-512 default → seeded |")
        L.append("|---|---|---:|---:|---:|")
        for host, name, engines in HOSTS:
            ts = threads[host]
            for c in CORPORA:
                lv, lt = best(comp, host, "libbrotli", c, 10, ts)
                cells = [f"{lv:.1f} @{lt}T"]
                for eng in ("avx2", "avx512"):
                    if eng in engines and best(scomp, host, eng, c, 10, ts):
                        # Default and seeded at the same thread count (the seeded run's best), so a
                        # host that slowed down between the two runs does not skew the comparison.
                        sv, st = best(scomp, host, eng, c, 10, ts)
                        dv = comp[(host, eng, c, 10, st)]
                        cells.append(f"{dv:.1f} → {sv:.1f} @{st}T ({sv / lv:.2f}x lib, {100.0 * (sv - dv) / dv:+.0f}%)")
                    else:
                        cells.append("—")
                L.append(f"| {name} | `{c}` | " + " | ".join(cells) + " |")
        L.append("")

    L.append("## Compression Results by Corpus\n")
    for c in CORPORA:
        L.append(f"### Compression — `{c}`\n")
        L.append("| host | threads | q9 `lib` / `avx2` / `avx512` (MB/s) | q10 `lib` / `avx2` / `avx512` (MB/s) | "
                 "q11 `lib` / `avx2` / `avx512` (MB/s) | q10 speedup (best ISA vs `lib`) |")
        L.append("|---|---:|---:|---:|---:|---:|")
        for host, name, engines in HOSTS:
            for t in threads[host]:
                cells = []
                for q in QS:
                    vals = [comp[(host, "libbrotli", c, q, t)]]
                    vals += [comp[(host, e, c, q, t)] if e in engines else None for e in ("avx2", "avx512")]
                    cells.append(" / ".join("—" if v is None else f"{v:.2f}" for v in vals))
                lib10 = comp[(host, "libbrotli", c, 10, t)]
                b10 = max(comp[(host, e, c, 10, t)] for e in engines)
                L.append(f"| {name} | {t} | " + " | ".join(cells) + f" | **{b10 / lib10:.2f}x** |")
        L.append("")

    L.append("## Decompression: Best Multi-Thread Summary (`8T+`)\n")
    L.append("| host | corpus | q | `libbrotli` Best MT (MB/s) | `abrotli` AVX2 Best MT (MB/s) | "
             "`abrotli` AVX-512 Best MT (MB/s) |")
    L.append("|---|---|---:|---:|---:|---:|")
    for host, name, engines in HOSTS:
        ts = threads[host]
        for c in SUMMARY_CORPORA:
            for q in QS:
                lv, lt = best(decomp, host, "libbrotli", c, q, ts)
                cells = [f"{lv:,.1f} @{lt}T"]
                for eng in ("avx2", "avx512"):
                    if eng in engines:
                        v, t = best(decomp, host, eng, c, q, ts)
                        cells.append(f"{v:,.1f} @{t}T ({100.0 * (v - lv) / lv:+.1f}%)")
                    else:
                        cells.append("—")
                L.append(f"| {name} | `{c}` | q{q} | " + " | ".join(cells) + " |")
    L.append("")

    L.append("## Decompression Results by Corpus\n")
    for c in CORPORA:
        L.append(f"### Decompression — `{c}`\n")
        L.append("| host | threads | q9 `lib` / `avx2` / `avx512` (MB/s) | q10 `lib` / `avx2` / `avx512` (MB/s) | "
                 "q11 `lib` / `avx2` / `avx512` (MB/s) | q10 best gain |")
        L.append("|---|---:|---:|---:|---:|---:|")
        for host, name, engines in HOSTS:
            for t in threads[host]:
                cells = []
                for q in QS:
                    vals = [decomp[(host, "libbrotli", c, q, t)]]
                    vals += [decomp[(host, e, c, q, t)] if e in engines else None for e in ("avx2", "avx512")]
                    cells.append(" / ".join("—" if v is None else f"{v:,.1f}" for v in vals))
                lib10 = decomp[(host, "libbrotli", c, 10, t)]
                b10 = max(decomp[(host, e, c, 10, t)] for e in engines)
                L.append(f"| {name} | {t} | " + " | ".join(cells) + f" | **{100.0 * (b10 - lib10) / lib10:+.1f}%** |")
        L.append("")

    with open(md_path, "w") as f:
        f.write(head + "\n".join(L).rstrip("\n") + "\n")


if __name__ == "__main__":
    main()
