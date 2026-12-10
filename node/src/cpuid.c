/* Copyright 2026 abrotli authors. Distributed under MIT license.

   CPU feature detection for the abrotli Node.js addon.

   This module is compiled for baseline x86-64 (no AVX flags), so it loads on
   any x86-64 CPU. node/lib/loader.js uses it to pick abrotli_avx2.node or
   abrotli_avx512.node. Both hardware support (CPUID) and OS support (XCR0
   via XGETBV: the OS saves YMM/ZMM state on context switches) are checked. */

#include <node_api.h>
#include <stdint.h>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
#define ABROTLI_X64 1
#else
#define ABROTLI_X64 0
#endif

#if ABROTLI_X64
static void Cpuid(uint32_t leaf, uint32_t subleaf, uint32_t r[4]) {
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
static uint64_t Xgetbv0(void) {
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
} Features;

static Features Detect(void) {
  Features f = {0};
#if ABROTLI_X64
  uint32_t r[4];
  uint32_t max_leaf;
  int osxsave, avx;
  uint64_t xcr0 = 0;
  f.x64 = 1;
  Cpuid(0, 0, r);
  max_leaf = r[0];
  if (max_leaf < 1) return f;
  Cpuid(1, 0, r);
  osxsave = (r[2] >> 27) & 1;
  avx = (r[2] >> 28) & 1;
  if (osxsave) xcr0 = Xgetbv0();
  /* XCR0 bit 1 = SSE (XMM), bit 2 = AVX (YMM upper halves). */
  f.os_ymm = osxsave && avx && ((xcr0 & 0x6) == 0x6);
  /* Bits 5..7 = opmask, ZMM0-15 upper halves, ZMM16-31. */
  f.os_zmm = f.os_ymm && ((xcr0 & 0xE0) == 0xE0);
  if (max_leaf < 7) return f;
  Cpuid(7, 0, r);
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

static napi_status SetBool(napi_env env, napi_value obj, const char* name,
                           int value) {
  napi_value v;
  napi_status st = napi_get_boolean(env, value != 0, &v);
  if (st != napi_ok) return st;
  return napi_set_named_property(env, obj, name, v);
}

static napi_value Init(napi_env env, napi_value exports) {
  Features f = Detect();
  /* The AVX-512 build uses -mavx512vbmi with GCC/Clang only; MSVC has no
     VBMI switch, so the Windows AVX-512 build does not require it. */
#if defined(_WIN32)
  const int need_vbmi = 0;
#else
  const int need_vbmi = 1;
#endif
  const int can_avx2 = f.x64 && f.avx2 && f.bmi1 && f.bmi2 && f.os_ymm;
  const int can_avx512 = can_avx2 && f.avx512f && f.avx512bw && f.avx512vl &&
                         f.avx512dq && (f.avx512vbmi || !need_vbmi) &&
                         f.os_zmm;
  napi_value features;
  if (napi_create_object(env, &features) != napi_ok) return NULL;
  SetBool(env, features, "x64", f.x64);
  SetBool(env, features, "avx2", f.avx2);
  SetBool(env, features, "bmi1", f.bmi1);
  SetBool(env, features, "bmi2", f.bmi2);
  SetBool(env, features, "osYmm", f.os_ymm);
  SetBool(env, features, "avx512f", f.avx512f);
  SetBool(env, features, "avx512bw", f.avx512bw);
  SetBool(env, features, "avx512vl", f.avx512vl);
  SetBool(env, features, "avx512dq", f.avx512dq);
  SetBool(env, features, "avx512vbmi", f.avx512vbmi);
  SetBool(env, features, "osZmm", f.os_zmm);
  napi_set_named_property(env, exports, "features", features);
  SetBool(env, exports, "avx2", can_avx2);
  SetBool(env, exports, "avx512", can_avx512);
  SetBool(env, exports, "avx512NeedsVbmi", need_vbmi);
  return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
