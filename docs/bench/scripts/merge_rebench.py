import csv, os, sys

RES = "/home/iaace/.gemini/antigravity/brain/a7d812ce-c498-48ea-971d-4c002c8d6eec/scratch/unified_bench/results"
NEW = "/home/iaace/.gemini/antigravity/brain/a7d812ce-c498-48ea-971d-4c002c8d6eec/scratch/unified_bench/rebench"
HOSTS = {"9800x3d": ["avx2", "avx512"], "9950x3d": ["avx2", "avx512"],
         "ai-max-395": ["avx2", "avx512"], "5950x": ["avx2"]}
REBENCH_Q = {9, 11}
ORDER = ["silesia", "web", "match-v4", "match-v5", "json-batch", "match-v5-new"]


def read(p):
    with open(p) as f:
        r = csv.DictReader(f, delimiter="\t")
        return r.fieldnames, list(r)


for host, engines in HOSTS.items():
    for eng in engines:
        for kind in ("default", "tuned"):
            old_p = f"{RES}/{host}_{eng}_{kind}_summary.tsv"
            new_p = f"{NEW}/{host}_{eng}_{kind}_q9_11.tsv"
            if not os.path.exists(new_p):
                print("MISSING new", new_p)
                continue
            hdr, old_rows = read(old_p)
            _, new_rows = read(new_p)
            kept = [r for r in old_rows if int(r["quality"]) not in REBENCH_Q]
            merged = kept + new_rows
            merged.sort(key=lambda r: (int(r["quality"]), ORDER.index(r["corpus"]), int(r["threads"])))
            with open(old_p, "w", newline="") as f:
                w = csv.DictWriter(f, fieldnames=hdr, delimiter="\t", lineterminator="\n")
                w.writeheader()
                w.writerows(merged)
            print(f"{old_p}: kept {len(kept)} + new {len(new_rows)} = {len(merged)}")
