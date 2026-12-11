/* Copyright 2026 abrotli authors. Distributed under MIT license.

   Shared x86-64 CPU/OS feature detection via CPUID and XGETBV(0).
   Must be compiled with baseline x86-64 flags (no AVX flags) so it can
   execute safely on any x86-64 CPU. */

#ifndef ABROTLI_COMMON_CPU_FEATURES_H_
#define ABROTLI_COMMON_CPU_FEATURES_H_

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
#define ABROTLI_X64 1
#else
#define ABROTLI_X64 0
#endif

#if ABROTLI_X64
static void AbrotliCpuid(uint32_t leaf, uint32_t subleaf, uint32_t r[4]) {
#if defined(_MSC_VER) && !defined(__clang__)
  int regs[4];
  __cpuidex(regs, (int)leaf, (int)subleaf);
  r[0] = (uint32_t)regs[0];
  r[1] = (uint32_t)regs[1];
  r[2] = (uint32_t)regs[2];
  r[3] = (uint32_t)regs[3];
#else
  uint32_t a, b, c, d;
  __asm__ __volatile__("cpuid"
                       : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                       : "a"(leaf), "c"(subleaf));
  r[0] = a;
  r[1] = b;
  r[2] = c;
  r[3] = d;
#endif
}

/* Only call when CPUID.1:ECX.OSXSAVE[bit 27] is set. */
static uint64_t AbrotliXgetbv0(void) {
#if defined(_MSC_VER) && !defined(__clang__)
  return (uint64_t)_xgetbv(0);
#else
  uint32_t lo, hi;
  __asm__ __volatile__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  return ((uint64_t)hi << 32) | lo;
#endif
}
#endif /* ABROTLI_X64 */

typedef struct {
  int x64;
  int avx2, bmi1, bmi2, os_ymm;
  int avx512f, avx512bw, avx512vl, avx512dq, avx512vbmi, os_zmm;
} AbrotliCpuFeatures;

#if defined(__GNUC__) || defined(__clang__)
#define ABROTLI_CPU_FEAT_UNUSED __attribute__((unused))
#else
#define ABROTLI_CPU_FEAT_UNUSED
#endif

static ABROTLI_CPU_FEAT_UNUSED AbrotliCpuFeatures AbrotliDetectCpuFeatures(void) {
  AbrotliCpuFeatures f = {0};
#if ABROTLI_X64
  uint32_t r[4];
  uint32_t max_leaf;
  int osxsave, avx;
  uint64_t xcr0 = 0;
  f.x64 = 1;
  AbrotliCpuid(0, 0, r);
  max_leaf = r[0];
  if (max_leaf < 1) return f;
  AbrotliCpuid(1, 0, r);
  osxsave = (r[2] >> 27) & 1;
  avx = (r[2] >> 28) & 1;
  if (osxsave) xcr0 = AbrotliXgetbv0();
  /* XCR0 bit 1 = SSE (XMM), bit 2 = AVX (YMM upper halves). */
  f.os_ymm = osxsave && avx && ((xcr0 & 0x6) == 0x6);
  /* Bits 5..7 = opmask, ZMM0-15 upper halves, ZMM16-31. */
  f.os_zmm = f.os_ymm && ((xcr0 & 0xE0) == 0xE0);
  if (max_leaf < 7) return f;
  AbrotliCpuid(7, 0, r);
  f.bmi1 = (r[1] >> 3) & 1;
  f.avx2 = (r[1] >> 5) & 1;
  f.bmi2 = (r[1] >> 8) & 1;
  f.avx512f = (r[1] >> 16) & 1;
  f.avx512dq = (r[1] >> 17) & 1;
  f.avx512bw = (r[1] >> 30) & 1;
  f.avx512vl = (r[1] >> 31) & 1;
  f.avx512vbmi = (r[2] >> 1) & 1;
#endif
  return f;
}

static ABROTLI_CPU_FEAT_UNUSED int AbrotliFormatMissingCpuFeatures(
    const AbrotliCpuFeatures* f, int req_avx2, int req_avx512,
    int req_vbmi, char* buf, size_t buf_size) {
  const char* missing[12];
  int count = 0;
  int i;
  size_t pos = 0;
  if (req_avx2 || req_avx512) {
    if (!f->x64) missing[count++] = "x86-64";
    if (!f->avx2) missing[count++] = "AVX2";
    if (!f->bmi1) missing[count++] = "BMI1";
    if (!f->bmi2) missing[count++] = "BMI2";
    if (!f->os_ymm) missing[count++] = "OS-YMM";
  }
  if (req_avx512) {
    if (!f->avx512f) missing[count++] = "AVX512F";
    if (!f->avx512bw) missing[count++] = "AVX512BW";
    if (!f->avx512vl) missing[count++] = "AVX512VL";
    if (!f->avx512dq) missing[count++] = "AVX512DQ";
    if (req_vbmi && !f->avx512vbmi) missing[count++] = "AVX512VBMI";
    if (!f->os_zmm) missing[count++] = "OS-ZMM";
  }
  if (buf && buf_size > 0) {
    buf[0] = '\0';
    for (i = 0; i < count; ++i) {
      int n = snprintf(buf + pos, buf_size - pos, "%s%s",
                       i == 0 ? "" : ", ", missing[i]);
      if (n < 0 || (size_t)n >= buf_size - pos) {
        pos = buf_size - 1;
        break;
      }
      pos += (size_t)n;
    }
  }
  return count;
}

#endif /* ABROTLI_COMMON_CPU_FEATURES_H_ */
