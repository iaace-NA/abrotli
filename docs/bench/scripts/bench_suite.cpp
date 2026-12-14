// bench_suite: unified compression + decompression benchmark program across engines
// (libbrotli, AVX2, AVX-512) matching vbrotli/docs/bench/cpu-* TSV output format.
//
// Usage:
//   bench_suite --bench <vbrotli_dec_bundle.bin> --lib <engine.so>
//               --engine <libbrotli|avx2|avx512> --threads 8,16[,32]
//               --qualities 9,10,11 --out <summary.tsv>
//               [--encoder-param KEY=VALUE]...
//
// With --encoder-param, compression goes through the streaming API
// (BrotliEncoderCreateInstance + BrotliEncoderSetParameter, size hint = input
// size, one BrotliEncoderCompressStream(FINISH) call), so encoder parameters
// such as abrotli's BROTLI_PARAM_Q10_SEEDED_SEARCH (256) can be set. Without it,
// BrotliEncoderCompress is used as before.
#include <brotli/decode.h>
#include <brotli/encode.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
static double ms_since(Clock::time_point t) {
  return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

static uint64_t fnv1a(const uint8_t* p, size_t n) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static uint8_t read_u8(std::ifstream& in) {
  uint8_t v = 0;
  in.read(reinterpret_cast<char*>(&v), 1);
  return v;
}
static uint32_t read_u32(std::ifstream& in) {
  uint32_t v = 0;
  in.read(reinterpret_cast<char*>(&v), 4);
  return v;
}
static uint64_t read_u64(std::ifstream& in) {
  uint64_t v = 0;
  in.read(reinterpret_cast<char*>(&v), 8);
  return v;
}

static std::vector<int> parse_ints(const std::string& s) {
  std::vector<int> v;
  std::stringstream ss(s);
  std::string tok;
  while (std::getline(ss, tok, ',')) {
    if (!tok.empty()) v.push_back(std::stoi(tok));
  }
  return v;
}

using FnCompress = BROTLI_BOOL (*)(int, int, BrotliEncoderMode, size_t,
                                   const uint8_t*, size_t*, uint8_t*);
using FnMaxCompressedSize = size_t (*)(size_t);
using FnDecompress = BrotliDecoderResult (*)(size_t, const uint8_t*, size_t*,
                                             uint8_t*);
using FnCreate = BrotliEncoderState* (*)(brotli_alloc_func, brotli_free_func, void*);
using FnSetParam = BROTLI_BOOL (*)(BrotliEncoderState*, BrotliEncoderParameter, uint32_t);
using FnStream = BROTLI_BOOL (*)(BrotliEncoderState*, BrotliEncoderOperation, size_t*,
                                 const uint8_t**, size_t*, uint8_t**, size_t*);
using FnIsFinished = BROTLI_BOOL (*)(BrotliEncoderState*);
using FnDestroy = void (*)(BrotliEncoderState*);

struct EngineApi {
  void* handle = nullptr;
  FnCompress compress = nullptr;
  FnMaxCompressedSize max_comp_size = nullptr;
  FnDecompress decompress = nullptr;
  FnCreate create = nullptr;
  FnSetParam set_param = nullptr;
  FnStream stream = nullptr;
  FnIsFinished is_finished = nullptr;
  FnDestroy destroy = nullptr;
  std::vector<std::pair<uint32_t, uint32_t>> extra_params;

  // BrotliEncoderCompress, or the streaming API when extra_params is set.
  bool Compress(int q, int lgwin, BrotliEncoderMode mode, size_t n,
                const uint8_t* in, size_t* out_size, uint8_t* out) const {
    if (extra_params.empty()) {
      return compress(q, lgwin, mode, n, in, out_size, out) != BROTLI_FALSE;
    }
    BrotliEncoderState* st = create(nullptr, nullptr, nullptr);
    if (!st) return false;
    bool ok = set_param(st, BROTLI_PARAM_QUALITY, static_cast<uint32_t>(q)) &&
              set_param(st, BROTLI_PARAM_LGWIN, static_cast<uint32_t>(lgwin)) &&
              set_param(st, BROTLI_PARAM_MODE, static_cast<uint32_t>(mode)) &&
              set_param(st, BROTLI_PARAM_SIZE_HINT,
                        static_cast<uint32_t>(std::min<size_t>(n, 1u << 30)));
    for (const auto& kv : extra_params) {
      ok = ok && set_param(st, static_cast<BrotliEncoderParameter>(kv.first), kv.second);
    }
    size_t avail_in = n, avail_out = *out_size;
    const uint8_t* next_in = in;
    uint8_t* next_out = out;
    ok = ok && stream(st, BROTLI_OPERATION_FINISH, &avail_in, &next_in, &avail_out,
                      &next_out, nullptr) && is_finished(st);
    destroy(st);
    if (ok) *out_size -= avail_out;
    return ok;
  }

  explicit EngineApi(const std::string& so_path) {
    handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
      throw std::runtime_error(std::string("dlopen failed: ") + dlerror());
    }
    compress = reinterpret_cast<FnCompress>(dlsym(handle, "BrotliEncoderCompress"));
    max_comp_size = reinterpret_cast<FnMaxCompressedSize>(
        dlsym(handle, "BrotliEncoderMaxCompressedSize"));
    decompress =
        reinterpret_cast<FnDecompress>(dlsym(handle, "BrotliDecoderDecompress"));
    create = reinterpret_cast<FnCreate>(dlsym(handle, "BrotliEncoderCreateInstance"));
    set_param = reinterpret_cast<FnSetParam>(dlsym(handle, "BrotliEncoderSetParameter"));
    stream = reinterpret_cast<FnStream>(dlsym(handle, "BrotliEncoderCompressStream"));
    is_finished = reinterpret_cast<FnIsFinished>(dlsym(handle, "BrotliEncoderIsFinished"));
    destroy = reinterpret_cast<FnDestroy>(dlsym(handle, "BrotliEncoderDestroyInstance"));
    if (!compress || !max_comp_size || !decompress || !create || !set_param ||
        !stream || !is_finished || !destroy) {
      throw std::runtime_error("missing Brotli symbol in " + so_path);
    }
  }
  ~EngineApi() {
    if (handle) dlclose(handle);
  }
  EngineApi(const EngineApi&) = delete;
  EngineApi& operator=(const EngineApi&) = delete;
};

static constexpr uint32_t kBundleMagic = 0x42444256u;  // "VBDB"
static constexpr int kLgwin = 22;

struct Entry {
  std::string corpus;
  std::string mode_str;
  BrotliEncoderMode mode = BROTLI_MODE_GENERIC;
  bool is_json_batch = false;
  uint64_t raw_size = 0;
  uint64_t raw_hash = 0;
  std::vector<uint8_t> raw;
  std::vector<uint8_t> br[3];  // reference compressed streams for q = 9, 10, 11
};

static std::vector<Entry> load_bundle(const std::string& path,
                                      const EngineApi& api) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open bundle: " + path);
  uint32_t magic = read_u32(in);
  if (magic != kBundleMagic) throw std::runtime_error("bad bundle magic");
  uint32_t n = read_u32(in);
  std::vector<Entry> entries(n);
  for (uint32_t idx = 0; idx < n; ++idx) {
    Entry& e = entries[idx];
    uint8_t clen = read_u8(in);
    e.corpus.resize(clen);
    in.read(&e.corpus[0], clen);
    e.is_json_batch = (read_u8(in) != 0);
    bool is_text = (e.corpus != "silesia" && e.corpus != "web");
    e.mode_str = is_text ? "text" : "generic";
    e.mode = is_text ? BROTLI_MODE_TEXT : BROTLI_MODE_GENERIC;
    e.raw_size = read_u64(in);
    e.raw_hash = read_u64(in);
    for (int qi = 0; qi < 3; ++qi) {
      uint32_t csz = read_u32(in);
      e.br[qi].resize(csz);
      if (csz > 0) in.read(reinterpret_cast<char*>(e.br[qi].data()), csz);
    }
  }
  if (!in) throw std::runtime_error("truncated bundle");

  unsigned hc = std::thread::hardware_concurrency();
  int nthreads = hc ? static_cast<int>(std::min<unsigned>(hc, 32)) : 8;
  std::atomic<size_t> next{0};
  std::atomic<size_t> failures{0};
  std::vector<std::thread> workers;
  workers.reserve(nthreads);
  for (int t = 0; t < nthreads; ++t) {
    workers.emplace_back([&]() {
      for (size_t idx;
           (idx = next.fetch_add(1, std::memory_order_relaxed)) < entries.size();) {
        Entry& e = entries[idx];
        e.raw.resize(static_cast<size_t>(e.raw_size));
        size_t dec_sz = static_cast<size_t>(e.raw_size);
        BrotliDecoderResult rc = api.decompress(e.br[0].size(), e.br[0].data(),
                                                &dec_sz, e.raw.data());
        if (rc != BROTLI_DECODER_RESULT_SUCCESS || dec_sz != e.raw_size ||
            fnv1a(e.raw.data(), dec_sz) != e.raw_hash) {
          failures.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& th : workers) th.join();
  if (failures.load() != 0) {
    throw std::runtime_error("bundle initial decode/hash verification failed");
  }
  return entries;
}

static size_t item_comp_cap(const EngineApi& api, size_t rsz) {
  size_t cap = api.max_comp_size(rsz);
  if (cap == 0) cap = rsz + (rsz >> 2) + 4096;
  return cap;
}

static double median_val(std::vector<double>& v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

static void emit_row(std::FILE* out, const std::string& corpus, int q,
                     const char* mode_str, int threads, size_t files,
                     uint64_t raw_bytes, uint64_t comp_bytes,
                     double comp_wall_ms, double decomp_wall_ms,
                     const std::string& note) {
  double c_mbps = comp_wall_ms > 0.0
                      ? (static_cast<double>(raw_bytes) / (comp_wall_ms * 1e3))
                      : 0.0;
  double d_mbps = decomp_wall_ms > 0.0
                      ? (static_cast<double>(raw_bytes) / (decomp_wall_ms * 1e3))
                      : 0.0;
  std::fprintf(out,
               "%s\t%d\t%s\t%d\t%zu\t%llu\t%llu\t%.3f\t%.3f\t%.3f\t%.3f\t%s\n",
               corpus.c_str(), q, mode_str, threads, files,
               static_cast<unsigned long long>(raw_bytes),
               static_cast<unsigned long long>(comp_bytes), comp_wall_ms, c_mbps,
               decomp_wall_ms, d_mbps, note.c_str());
  std::fflush(out);
}

}  // namespace

int main(int argc, char** argv) {
  std::string bundle_path;
  std::string lib_path;
  std::string engine_name = "unknown";
  std::string out_path;
  std::vector<int> thread_counts = {8, 16};
  std::vector<int> qualities = {9, 10, 11};
  std::vector<std::pair<uint32_t, uint32_t>> encoder_params;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--bench" && i + 1 < argc) {
      bundle_path = argv[++i];
    } else if (a == "--lib" && i + 1 < argc) {
      lib_path = argv[++i];
    } else if (a == "--engine" && i + 1 < argc) {
      engine_name = argv[++i];
    } else if (a == "--out" && i + 1 < argc) {
      out_path = argv[++i];
    } else if (a == "--threads" && i + 1 < argc) {
      thread_counts = parse_ints(argv[++i]);
    } else if (a == "--qualities" && i + 1 < argc) {
      qualities = parse_ints(argv[++i]);
    } else if (a == "--encoder-param" && i + 1 < argc) {
      const std::string kv = argv[++i];
      const size_t eq = kv.find('=');
      if (eq == std::string::npos) {
        std::fprintf(stderr, "--encoder-param needs KEY=VALUE: %s\n", kv.c_str());
        return 2;
      }
      encoder_params.emplace_back(static_cast<uint32_t>(std::stoul(kv.substr(0, eq))),
                                  static_cast<uint32_t>(std::stoul(kv.substr(eq + 1))));
    } else {
      std::fprintf(stderr, "unknown or incomplete arg: %s\n", a.c_str());
      return 2;
    }
  }
  if (bundle_path.empty() || lib_path.empty() || out_path.empty()) {
    std::fprintf(
        stderr,
        "Usage: bench_suite --bench <bundle.bin> --lib <engine.so> "
        "--engine <libbrotli|avx2|avx512> --threads 8,16[,32] "
        "--qualities 9,10,11 --out <summary.tsv>\n");
    return 2;
  }

  EngineApi api(lib_path);
  api.extra_params = encoder_params;
  const auto t_load0 = Clock::now();
  std::vector<Entry> entries = load_bundle(bundle_path, api);
  std::fprintf(stderr,
               "[%s] Loaded & verified %zu streams in %.1f ms from %s\n",
               engine_name.c_str(), entries.size(), ms_since(t_load0),
               bundle_path.c_str());

  const std::vector<std::string> corpora_order = {
      "silesia", "web", "match-v4", "match-v5", "json-batch", "match-v5-new"};
  std::map<std::string, std::vector<size_t>> corpus_idx;
  for (size_t i = 0; i < entries.size(); ++i) {
    corpus_idx[entries[i].corpus].push_back(i);
    if (entries[i].is_json_batch) corpus_idx["json-batch"].push_back(i);
  }
  for (const auto& c : corpora_order) {
    auto& v = corpus_idx[c];
    std::sort(v.begin(), v.end(), [&](size_t a, size_t b) {
      return entries[a].raw_size > entries[b].raw_size;
    });
  }

  std::FILE* out = std::fopen(out_path.c_str(), "w");
  if (!out) {
    std::fprintf(stderr, "cannot open output: %s\n", out_path.c_str());
    return 1;
  }
  std::fprintf(
      out,
      "corpus\tquality\tmode\tthreads\tfiles\tinput_bytes\tcomp_bytes\t"
      "comp_wall_ms\tcomp_MBps\tdecomp_wall_ms\tdecomp_MBps\tnote\n");
  std::fflush(out);

  std::string row_note = "engine=" + engine_name;
  for (const auto& kv : encoder_params) {
    row_note += " param" + std::to_string(kv.first) + "=" + std::to_string(kv.second);
  }

  for (int q : qualities) {
    if (q < 9 || q > 11) {
      std::fprintf(stderr, "unsupported quality %d\n", q);
      std::fclose(out);
      return 2;
    }
    const int qi = q - 9;

    for (const auto& c : corpora_order) {
      const std::vector<size_t>& idx = corpus_idx[c];
      const char* mode_str = (c == "silesia" || c == "web") ? "generic" : "text";
      uint64_t raw_bytes = 0;
      size_t max_raw_sz = 1;
      size_t max_comp_cap = 1024;
      for (size_t id : idx) {
        size_t rsz = static_cast<size_t>(entries[id].raw_size);
        raw_bytes += rsz;
        if (rsz > max_raw_sz) max_raw_sz = rsz;
        size_t cap = item_comp_cap(api, rsz);
        if (cap > max_comp_cap) max_comp_cap = cap;
      }

      const int comp_reps = (q == 9 ? 2 : 1);
      bool corpus_verified = false;
      uint64_t verified_comp_bytes = 0;

      for (int nt : thread_counts) {
        // --- 1. Compression benchmark ---
        double best_comp_ms = 1e18;
        uint64_t run_comp_bytes = 0;

        if (!corpus_verified) {
          // Pre-allocate verify buffers once outside timer to check round-trip
          // encode->decode + FNV-1a parity without perturbing timed execution.
          std::vector<std::vector<uint8_t>> verify_bufs(idx.size());
          std::vector<size_t> verify_sizes(idx.size(), 0);
          for (size_t pos = 0; pos < idx.size(); ++pos) {
            verify_bufs[pos].resize(
                item_comp_cap(api, static_cast<size_t>(entries[idx[pos]].raw_size)));
          }

          for (int rep = 0; rep < comp_reps; ++rep) {
            std::atomic<size_t> next{0};
            std::atomic<uint64_t> comp_sum{0};
            std::atomic<size_t> failures{0};
            std::vector<std::thread> workers;
            workers.reserve(nt);

            const auto t0 = Clock::now();
            for (int t = 0; t < nt; ++t) {
              workers.emplace_back([&]() {
                uint64_t local_comp = 0;
                for (size_t pos;
                     (pos = next.fetch_add(1, std::memory_order_relaxed)) < idx.size();) {
                  const Entry& e = entries[idx[pos]];
                  size_t out_sz = verify_bufs[pos].size();
                  if (!api.Compress(q, kLgwin, e.mode, e.raw.size(),
                                    e.raw.data(), &out_sz,
                                    verify_bufs[pos].data())) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                  }
                  verify_sizes[pos] = out_sz;
                  local_comp += out_sz;
                }
                comp_sum.fetch_add(local_comp, std::memory_order_relaxed);
              });
            }
            for (auto& th : workers) th.join();
            const double elapsed = ms_since(t0);

            if (failures.load() != 0) {
              std::fprintf(stderr, "FATAL: compress failed (%s q=%d %s %dT)\n",
                           engine_name.c_str(), q, c.c_str(), nt);
              std::fclose(out);
              return 1;
            }
            if (elapsed < best_comp_ms) {
              best_comp_ms = elapsed;
              run_comp_bytes = comp_sum.load();
            }
          }

          // Verify compressed outputs in parallel outside timed region.
          std::atomic<size_t> vnext{0};
          std::atomic<size_t> vfail{0};
          std::vector<std::thread> vworkers;
          unsigned vhc = std::thread::hardware_concurrency();
          int vnt = vhc ? static_cast<int>(std::min<unsigned>(vhc, 32)) : 8;
          vworkers.reserve(vnt);
          for (int t = 0; t < vnt; ++t) {
            vworkers.emplace_back([&]() {
              std::vector<uint8_t> dbuf(max_raw_sz);
              for (size_t pos;
                   (pos = vnext.fetch_add(1, std::memory_order_relaxed)) < idx.size();) {
                const Entry& e = entries[idx[pos]];
                size_t dsz = static_cast<size_t>(e.raw_size);
                BrotliDecoderResult rc = api.decompress(
                    verify_sizes[pos], verify_bufs[pos].data(), &dsz, dbuf.data());
                if (rc != BROTLI_DECODER_RESULT_SUCCESS || dsz != e.raw_size ||
                    fnv1a(dbuf.data(), dsz) != e.raw_hash) {
                  vfail.fetch_add(1, std::memory_order_relaxed);
                  return;
                }
              }
            });
          }
          for (auto& th : vworkers) th.join();
          if (vfail.load() != 0) {
            std::fprintf(stderr,
                         "FATAL: compress->decompress verify failed (%s q=%d %s)\n",
                         engine_name.c_str(), q, c.c_str());
            std::fclose(out);
            return 1;
          }
          corpus_verified = true;
          verified_comp_bytes = run_comp_bytes;
        } else {
          std::vector<std::vector<uint8_t>> worker_bufs(
              static_cast<size_t>(nt), std::vector<uint8_t>(max_comp_cap));
          for (int rep = 0; rep < comp_reps; ++rep) {
            std::atomic<size_t> next{0};
            std::atomic<uint64_t> comp_sum{0};
            std::atomic<size_t> failures{0};
            std::vector<std::thread> workers;
            workers.reserve(nt);

            const auto t0 = Clock::now();
            for (int t = 0; t < nt; ++t) {
              workers.emplace_back([&, t]() {
                std::vector<uint8_t>& obuf = worker_bufs[static_cast<size_t>(t)];
                uint64_t local_comp = 0;
                for (size_t pos;
                     (pos = next.fetch_add(1, std::memory_order_relaxed)) < idx.size();) {
                  const Entry& e = entries[idx[pos]];
                  size_t out_sz = obuf.size();
                  if (!api.Compress(q, kLgwin, e.mode, e.raw.size(),
                                    e.raw.data(), &out_sz, obuf.data())) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                  }
                  local_comp += out_sz;
                }
                comp_sum.fetch_add(local_comp, std::memory_order_relaxed);
              });
            }
            for (auto& th : workers) th.join();
            const double elapsed = ms_since(t0);

            if (failures.load() != 0 || comp_sum.load() != verified_comp_bytes) {
              std::fprintf(stderr,
                           "FATAL: compress failure or nondeterminism (%s q=%d %s %dT)\n",
                           engine_name.c_str(), q, c.c_str(), nt);
              std::fclose(out);
              return 1;
            }
            if (elapsed < best_comp_ms) {
              best_comp_ms = elapsed;
              run_comp_bytes = comp_sum.load();
            }
          }
        }

        // --- 2. Decompression benchmark (reference libbrotli streams) ---
        std::vector<std::vector<uint8_t>> dec_bufs(
            static_cast<size_t>(nt), std::vector<uint8_t>(max_raw_sz));
        std::vector<double> dec_samples;
        dec_samples.reserve(3);
        for (int rep = 0; rep < 4; ++rep) {  // rep 0 = warmup, reps 1..3 = timed
          std::atomic<size_t> next{0};
          std::atomic<size_t> failures{0};
          std::vector<std::thread> workers;
          workers.reserve(nt);

          const auto t0 = Clock::now();
          for (int t = 0; t < nt; ++t) {
            workers.emplace_back([&, t]() {
              std::vector<uint8_t>& dbuf = dec_bufs[static_cast<size_t>(t)];
              for (size_t pos;
                   (pos = next.fetch_add(1, std::memory_order_relaxed)) < idx.size();) {
                const Entry& e = entries[idx[pos]];
                size_t dsz = static_cast<size_t>(e.raw_size);
                BrotliDecoderResult rc = api.decompress(
                    e.br[qi].size(), e.br[qi].data(), &dsz, dbuf.data());
                if (rc != BROTLI_DECODER_RESULT_SUCCESS || dsz != e.raw_size) {
                  failures.fetch_add(1, std::memory_order_relaxed);
                  return;
                }
              }
            });
          }
          for (auto& th : workers) th.join();
          const double elapsed = ms_since(t0);
          if (failures.load() != 0) {
            std::fprintf(stderr, "FATAL: decompress failed (%s q=%d %s %dT)\n",
                         engine_name.c_str(), q, c.c_str(), nt);
            std::fclose(out);
            return 1;
          }
          if (rep > 0) dec_samples.push_back(elapsed);
        }
        const double med_dec_ms = median_val(dec_samples);

        emit_row(out, c, q, mode_str, nt, idx.size(), raw_bytes, run_comp_bytes,
                 best_comp_ms, med_dec_ms, row_note);
        std::fprintf(stderr,
                     "[%s q%d %-13s %2dT] comp %.2f MB/s (%llu B), decomp %.1f MB/s\n",
                     engine_name.c_str(), q, c.c_str(), nt,
                     raw_bytes / (best_comp_ms * 1e3),
                     static_cast<unsigned long long>(run_comp_bytes),
                     raw_bytes / (med_dec_ms * 1e3));
      }
    }
  }

  std::fclose(out);
  return 0;
}
