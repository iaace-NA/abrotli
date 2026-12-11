#!/usr/bin/env bash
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

log "Capturing machine metadata -> ${HOST_TAG}_machine.txt"
{
  echo "=== hostname ==="
  hostname
  echo "=== uname -a ==="
  uname -a
  echo "=== lscpu ==="
  lscpu
  echo "=== gcc ==="
  gcc --version
  echo "=== g++ ==="
  g++ --version
  echo "=== glibc ==="
  ldd --version | sed -n '1p'
  echo "=== free -h ==="
  free -h
} > "${HOST_TAG}_machine.txt" 2>&1

log "Unpacking libbrotli_ref.tar.gz and abrotli_master.tar.gz"
rm -rf src_ref src_abrotli
mkdir -p src_ref src_abrotli
tar -xzf libbrotli_ref.tar.gz --strip-components=1 -C src_ref
tar -xzf abrotli_master.tar.gz --strip-components=1 -C src_abrotli

NPROC="$(nproc || echo 8)"

log "Compiling unified bench_suite executable"
g++ -O3 -DNDEBUG -std=c++17 -Isrc_abrotli/c/include bench_suite.cpp -ldl -pthread -o bench_suite

build_so() {
  local src_dir="$1"
  local isa_flags="$2"
  local out_so="$3"
  local obj_dir="obj_${out_so%.so}"

  rm -rf "$obj_dir"
  mkdir -p "$obj_dir"

  log "Compiling $out_so ($src_dir, flags='$isa_flags') using $NPROC jobs"
  local pids=()
  local count=0
  for src in "$src_dir"/c/common/*.c "$src_dir"/c/dec/*.c "$src_dir"/c/enc/*.c; do
    local base sub
    base="$(basename "$src" .c)"
    sub="$(basename "$(dirname "$src")")"
    gcc -O3 -DNDEBUG -fPIC $isa_flags -I"$src_dir/c/include" -I"$src_dir/c" -c "$src" -o "$obj_dir/${sub}_${base}.o" &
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

  local def_out="${HOST_TAG}_${eng}_default_summary.tsv"
  log "Running bench_suite engine=$eng (default malloc, q9/q10/q11, threads=$THREADS_CSV) -> $def_out"
  ./bench_suite --bench vbrotli_dec_bundle.bin --lib "./$so" --engine "$eng" \
    --threads "$THREADS_CSV" --qualities 9,10,11 --out "$def_out" 2>> "$LOG"

  local tuned_qs="9"
  if [ "$RUN_TUNED_Q1011" = "1" ]; then
    tuned_qs="9,10,11"
  fi
  local tuned_out="${HOST_TAG}_${eng}_tuned_summary.tsv"
  log "Running bench_suite engine=$eng (tuned malloc, q=$tuned_qs, threads=$THREADS_CSV) -> $tuned_out"
  MALLOC_MMAP_THRESHOLD_=33554432 MALLOC_TRIM_THRESHOLD_=17179869184 MALLOC_TOP_PAD_=268435456 \
    ./bench_suite --bench vbrotli_dec_bundle.bin --lib "./$so" --engine "$eng" \
    --threads "$THREADS_CSV" --qualities "$tuned_qs" --out "$tuned_out" 2>> "$LOG"
}

AVX2_FLAGS="-mavx2 -mbmi -mbmi2"
AVX512_FLAGS="-mavx2 -mbmi -mbmi2 -mavx512f -mavx512bw -mavx512vl -mavx512dq -mavx512vbmi"

build_so src_ref     ""              libbrotli_ref.so
build_so src_abrotli "$AVX2_FLAGS"   libabrotli_avx2.so
if [ "$HAS_AVX512" = "1" ]; then
  build_so src_abrotli "$AVX512_FLAGS" libabrotli_avx512.so
fi

run_engine avx2      libabrotli_avx2.so
if [ "$HAS_AVX512" = "1" ]; then
  run_engine avx512  libabrotli_avx512.so
fi
run_engine libbrotli libbrotli_ref.so

log "ALL UNIFIED BENCHMARKS COMPLETE"
