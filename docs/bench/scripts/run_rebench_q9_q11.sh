#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -ne 5 ]; then
  echo "Usage: $0 <work_dir> <host_tag> <threads_csv> <has_avx512:0|1> <run_tuned_q11:0|1>" >&2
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
RUN_TUNED_Q11="$5"

cd "$WORK_DIR"
LOG="$WORK_DIR/rebench.log"
: > "$LOG"

log() {
  echo "[$(date '+%Y-%m-%d %H:%M:%S')] [$HOST_TAG] $*" | tee -a "$LOG"
}

log "Unpacking abrotli_master_new.tar.gz"
rm -rf src_abrotli_new
mkdir -p src_abrotli_new
tar -xzf abrotli_master_new.tar.gz --strip-components=1 -C src_abrotli_new

NPROC="$(nproc || echo 8)"

log "Compiling bench_suite"
g++ -O3 -DNDEBUG -std=c++17 -Isrc_abrotli_new/c/include bench_suite.cpp -ldl -pthread -o bench_suite

build_so() {
  local isa_flags="$1"
  local out_so="$2"
  local obj_dir="obj_new_${out_so%.so}"

  rm -rf "$obj_dir"
  mkdir -p "$obj_dir"

  log "Compiling $out_so (flags='$isa_flags') using $NPROC jobs"
  local pids=()
  local count=0
  for src in src_abrotli_new/c/common/*.c src_abrotli_new/c/dec/*.c src_abrotli_new/c/enc/*.c; do
    local base sub
    base="$(basename "$src" .c)"
    sub="$(basename "$(dirname "$src")")"
    gcc -O3 -DNDEBUG -fPIC $isa_flags -Isrc_abrotli_new/c/include -Isrc_abrotli_new/c -c "$src" -o "$obj_dir/${sub}_${base}.o" &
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

run_engine() {
  local eng="$1"
  local so="$2"

  local def_out="${HOST_TAG}_${eng}_default_q9_11.tsv"
  log "Running bench_suite engine=$eng (default malloc, q=9,11, threads=$THREADS_CSV) -> $def_out"
  ./bench_suite --bench vbrotli_dec_bundle.bin --lib "./$so" --engine "$eng" \
    --threads "$THREADS_CSV" --qualities 9,11 --out "$def_out" 2>> "$LOG"

  local tuned_qs="9"
  if [ "$RUN_TUNED_Q11" = "1" ]; then
    tuned_qs="9,11"
  fi
  local tuned_out="${HOST_TAG}_${eng}_tuned_q9_11.tsv"
  log "Running bench_suite engine=$eng (tuned malloc, q=$tuned_qs, threads=$THREADS_CSV) -> $tuned_out"
  MALLOC_MMAP_THRESHOLD_=33554432 MALLOC_TRIM_THRESHOLD_=17179869184 MALLOC_TOP_PAD_=268435456 \
    ./bench_suite --bench vbrotli_dec_bundle.bin --lib "./$so" --engine "$eng" \
    --threads "$THREADS_CSV" --qualities "$tuned_qs" --out "$tuned_out" 2>> "$LOG"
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

log "Q9/Q11 REBENCH COMPLETE"
