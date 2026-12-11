/* Copyright 2026 abrotli authors. Distributed under MIT license.

   CPU feature detection for the abrotli Node.js addon.

   This module is compiled for baseline x86-64 (no AVX flags), so it loads on
   any x86-64 CPU. node/lib/loader.js uses it to pick abrotli_avx2.node or
   abrotli_avx512.node. Both hardware support (CPUID) and OS support (XCR0
   via XGETBV: the OS saves YMM/ZMM state on context switches) are checked. */

#include <node_api.h>

#include "common/cpu_features.h"

static napi_status SetBool(napi_env env, napi_value obj, const char* name,
                           int value) {
  napi_value v;
  napi_status st = napi_get_boolean(env, value != 0, &v);
  if (st != napi_ok) return st;
  return napi_set_named_property(env, obj, name, v);
}

static napi_value Init(napi_env env, napi_value exports) {
  AbrotliCpuFeatures f = AbrotliDetectCpuFeatures();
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
