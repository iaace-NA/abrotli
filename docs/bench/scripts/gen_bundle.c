/* gen_bundle <list> <out>: list lines "corpus json_batch_flag path". Writes the VBDB bundle read by
   docs/bench/scripts/bench_suite.cpp: reference streams at q9/q10/q11, lgwin 22, text mode except silesia/web. */
#include <brotli/encode.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { char corpus[32]; int jb; char path[1024]; uint64_t n, h; uint8_t* br[3]; size_t bn[3]; } E;
static E* es; static size_t ne; static size_t nxt; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static int fail;
static uint64_t fnv(const uint8_t* p, size_t n) { uint64_t h = 14695981039346656037ULL; size_t i;
  for (i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ULL; } return h; }
static void* work(void* a) { (void)a;
  for (;;) { size_t i; E* e; FILE* f; uint8_t* in; int q;
    pthread_mutex_lock(&mu); i = nxt++; pthread_mutex_unlock(&mu); if (i >= ne) return 0;
    e = &es[i]; f = fopen(e->path, "rb"); if (!f) { perror(e->path); fail = 1; return 0; }
    fseek(f, 0, SEEK_END); e->n = (uint64_t)ftell(f); fseek(f, 0, SEEK_SET);
    in = malloc(e->n + 1); if (fread(in, 1, e->n, f) != e->n) { fail = 1; return 0; } fclose(f);
    e->h = fnv(in, e->n);
    for (q = 9; q <= 11; ++q) {
      int text = strcmp(e->corpus, "silesia") && strcmp(e->corpus, "web");
      size_t cap = BrotliEncoderMaxCompressedSize(e->n) + 1024; uint8_t* o = malloc(cap);
      if (!BrotliEncoderCompress(q, 22, text ? BROTLI_MODE_TEXT : BROTLI_MODE_GENERIC, e->n, in, &cap, o)) { fail = 1; return 0; }
      e->br[q - 9] = o; e->bn[q - 9] = cap; }
    free(in); }
}
static void w32(FILE* f, uint32_t v) { fwrite(&v, 4, 1, f); }
static void w64(FILE* f, uint64_t v) { fwrite(&v, 8, 1, f); }
int main(int argc, char** argv) {
  FILE* l = fopen(argv[1], "r"); char line[1200]; size_t cap = 4096, i; pthread_t t[8]; FILE* o;
  es = calloc(cap, sizeof(E));
  while (fgets(line, sizeof line, l)) { E* e = &es[ne]; if (sscanf(line, "%31s %d %1023s", e->corpus, &e->jb, e->path) == 3) ne++; }
  for (i = 0; i < 8; ++i) pthread_create(&t[i], 0, work, 0);
  for (i = 0; i < 8; ++i) pthread_join(t[i], 0);
  if (fail) { fprintf(stderr, "FAILED\n"); return 1; }
  o = fopen(argv[2], "wb"); w32(o, 0x42444256u); w32(o, (uint32_t)ne);
  for (i = 0; i < ne; ++i) { E* e = &es[i]; int q; uint8_t cl = (uint8_t)strlen(e->corpus), jb = (uint8_t)e->jb;
    fwrite(&cl, 1, 1, o); fwrite(e->corpus, 1, cl, o); fwrite(&jb, 1, 1, o); w64(o, e->n); w64(o, e->h);
    for (q = 0; q < 3; ++q) { w32(o, (uint32_t)e->bn[q]); fwrite(e->br[q], 1, e->bn[q], o); } }
  fclose(o);
  { const char* cs[] = {"silesia","web","match-v4","match-v5","match-v5-new"}; int c;
    for (c = 0; c < 5; ++c) { uint64_t r = 0, s[3] = {0,0,0}; size_t k = 0; int q;
      for (i = 0; i < ne; ++i) if (!strcmp(es[i].corpus, cs[c])) { k++; r += es[i].n; for (q = 0; q < 3; ++q) s[q] += es[i].bn[q]; }
      printf("%-13s %4zu files %12llu B  q9 %llu  q10 %llu  q11 %llu\n", cs[c], k, (unsigned long long)r,
             (unsigned long long)s[0], (unsigned long long)s[1], (unsigned long long)s[2]); }
    { size_t k = 0; uint64_t r = 0; for (i = 0; i < ne; ++i) if (es[i].jb) { k++; r += es[i].n; }
      printf("json-batch    %4zu files %12llu B (flagged)\n", k, (unsigned long long)r); } }
  return 0;
}
