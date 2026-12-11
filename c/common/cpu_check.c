/* Copyright 2026 abrotli authors. Distributed under MIT license.

   Load-time CPU/OS feature check for CMake builds of abrotli.
   Compiled into brotlicommon WITHOUT AVX2/AVX-512 compiler flags so the check
   runs safely on any x86-64 CPU and aborts with a clear message instead of
   crashing with SIGILL. */

#if defined(ABROTLI_REQUIRE_AVX2) || defined(ABROTLI_REQUIRE_AVX512)

#include <stdio.h>
#include <stdlib.h>

#include "cpu_features.h"

static void AbrotliCheckCpu(void) {
  AbrotliCpuFeatures f = AbrotliDetectCpuFeatures();
  char missing[256];
#ifdef ABROTLI_REQUIRE_AVX2
  const int req_avx2 = 1;
#else
  const int req_avx2 = 0;
#endif
#ifdef ABROTLI_REQUIRE_AVX512
  const int req_avx512 = 1;
#else
  const int req_avx512 = 0;
#endif
#ifdef ABROTLI_REQUIRE_AVX512VBMI
  const int req_vbmi = 1;
#else
  const int req_vbmi = 0;
#endif

#ifdef ABROTLI_CPU_CHECK_FORCE_FAIL_AVX2
  f.avx2 = 0;
#endif

  if (AbrotliFormatMissingCpuFeatures(&f, req_avx2, req_avx512, req_vbmi,
                                      missing, sizeof(missing)) > 0) {
    fprintf(stderr,
            "abrotli: CPU/OS lacks required feature(s): %s "
            "(rebuild with -DABROTLI_ENABLE_AVX2=OFF%s)\n",
            missing, req_avx512 ? " -DABROTLI_ENABLE_AVX512=OFF" : "");
    abort();
  }
}

#if defined(_MSC_VER) && !defined(__clang__)
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU")) void (*abrotli_cpu_check_init)(void) =
    AbrotliCheckCpu;
#if defined(_M_X64) || defined(_M_AMD64)
#pragma comment(linker, "/include:abrotli_cpu_check_init")
#endif
#else
__attribute__((constructor)) static void AbrotliCheckCpuConstructor(void) {
  AbrotliCheckCpu();
}
#endif

#else /* !ABROTLI_REQUIRE_AVX2 && !ABROTLI_REQUIRE_AVX512 */
typedef int abrotli_cpu_check_unused;
#endif
