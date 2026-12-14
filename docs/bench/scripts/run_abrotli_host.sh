#!/usr/bin/env bash
# Re-run only the abrotli engines (AVX2, optionally AVX-512) at q9/q10/q11 against an existing
# vbrotli_dec_bundle.bin. libbrotli rows are not re-measured: the reference library does not change.
#
# With SEEDED=1 in the environment, runs only quality 10 with BROTLI_PARAM_Q10_SEEDED_SEARCH (256) = 1
# instead, writing <host_tag>_<engine>_seeded_{default,tuned}_summary.tsv.
#
# Inputs in <work_dir>: bench_suite.cpp, vbrotli_dec_bundle.bin (see gen_bundle.c), abrotli.tar.gz
# (a `git archive` of the abrotli commit under test). Outputs <host_tag>_<engine>_{default,tuned}_summary.tsv
# in the same format as run_unified_host.sh.
set -euo pipefail

if [ "$#" -ne 5 ]; then
  echo "Usage: $0 <work_dir> <host_tag> <threads_csv> <has_avx512:0|1> <run_tuned_q1011:0|1>" >&2
  exit 2
fi

WORK_DIR="$1"
HOST_TAG="$2"
if [[ ! "$HOST_TAG" =~ ^[A-Za-z0-9_-]+$ ]]; then
  echo "Error: invalid HOST_TAG '$HOST_TAG' (must match ^[A-Za-z0-9_-]+$)" >&2
  exit 2
fi
THREADS_CSV="$3"
HAS_AVX512="$4"
RUN_TUNED_Q1011="$5"

cd "$WORK_DIR"
LOG="$WORK_DIR/run.log"
: > "$LOG"

log() {
  echo "[$(date '+%Y-%m-%d %H:%M:%S')] [$HOST_TAG] $*" | tee -a "$LOG"
}

log "Unpacking abrotli.tar.gz"
rm -rf src_abrotli
mkdir -p src_abrotli
tar -xzf abrotli.tar.gz -C src_abrotli

NPROC="$(nproc || echo 8)"

log "Compiling bench_suite"
g++ -O3 -DNDEBUG -std=c++17 -Isrc_abrotli/c/include bench_suite.cpp -ldl -pthread -o bench_suite

build_so() {
  local isa_flags="$1"
  local out_so="$2"
  local obj_dir="obj_${out_so%.so}"

  rm -rf "$obj_dir"
  mkdir -p "$obj_dir"

  log "Compiling $out_so (flags='$isa_flags') using $NPROC jobs"
  local pids=()
  local count=0
  for src in src_abrotli/c/common/*.c src_abrotli/c/dec/*.c src_abrotli/c/enc/*.c; do
    local base sub
    base="$(basename "$src" .c)"
    sub="$(basename "$(dirname "$src")")"
    gcc -O3 -DNDEBUG -fPIC $isa_flags -Isrc_abrotli/c/include -Isrc_abrotli/c -c "$src" \
      -o "$obj_dir/${sub}_${base}.o" &
    pids+=($!)
    count=$((count + 1))
    if [ $((count % NPROC)) -eq 0 ]; then
      for pid in "${pids[@]}"; do wait "$pid"; done
      pids=()
    fi
  done
  for pid in "${pids[@]}"; do wait "$pid"; done

  gcc -shared -o "$out_so" "$obj_dir"/*.o -lm
  log "Built $out_so successfully"
}

SEEDED="${SEEDED:-0}"
if [ "$SEEDED" = "1" ]; then
  QS_ALL="10"; QS_TUNED_MIN=""; QS_TUNED_ALL="10"; SUFFIX="_seeded"; EXTRA=(--encoder-param 256=1)
else
  QS_ALL="9,10,11"; QS_TUNED_MIN="9"; QS_TUNED_ALL="9,10,11"; SUFFIX=""; EXTRA=()
fi

run_engine() {
  local eng="$1"
  local so="$2"

  local def_out="${HOST_TAG}_${eng}${SUFFIX}_default_summary.tsv"
  log "Running bench_suite engine=$eng (default malloc, q=$QS_ALL, threads=$THREADS_CSV ${EXTRA[*]}) -> $def_out"
  ./bench_suite --bench vbrotli_dec_bundle.bin --lib "./$so" --engine "$eng" \
    --threads "$THREADS_CSV" --qualities "$QS_ALL" "${EXTRA[@]}" --out "$def_out" 2>> "$LOG"

  local tuned_qs="$QS_TUNED_MIN"
  if [ "$RUN_TUNED_Q1011" = "1" ]; then
    tuned_qs="$QS_TUNED_ALL"
  fi
  [ -z "$tuned_qs" ] && return 0
  local tuned_out="${HOST_TAG}_${eng}${SUFFIX}_tuned_summary.tsv"
  log "Running bench_suite engine=$eng (tuned malloc, q=$tuned_qs, threads=$THREADS_CSV) -> $tuned_out"
  MALLOC_MMAP_THRESHOLD_=33554432 MALLOC_TRIM_THRESHOLD_=17179869184 MALLOC_TOP_PAD_=268435456 \
    ./bench_suite --bench vbrotli_dec_bundle.bin --lib "./$so" --engine "$eng" \
    --threads "$THREADS_CSV" --qualities "$tuned_qs" "${EXTRA[@]}" --out "$tuned_out" 2>> "$LOG"
}

AVX2_FLAGS="-mavx2 -mbmi -mbmi2"
AVX512_FLAGS="-mavx2 -mbmi -mbmi2 -mavx512f -mavx512bw -mavx512vl -mavx512dq -mavx512vbmi"

build_so "$AVX2_FLAGS" libabrotli_avx2.so
if [ "$HAS_AVX512" = "1" ]; then
  build_so "$AVX512_FLAGS" libabrotli_avx512.so
fi

run_engine avx2 libabrotli_avx2.so
if [ "$HAS_AVX512" = "1" ]; then
  run_engine avx512 libabrotli_avx512.so
fi

log "ABROTLI BENCHMARKS COMPLETE"
