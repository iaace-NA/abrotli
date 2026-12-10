/* Copyright 2010 Google Inc. All Rights Reserved.

   Distributed under MIT license.
   See file LICENSE for detail or copy at https://opensource.org/licenses/MIT
*/

/* Function to find maximal matching prefixes of strings. */

#ifndef BROTLI_ENC_FIND_MATCH_LENGTH_H_
#define BROTLI_ENC_FIND_MATCH_LENGTH_H_

#include "common/platform.h"

#if defined(__AVX2__) || defined(__AVX512F__)
#include <immintrin.h>
#endif

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

/* Separate implementation for little-endian 64-bit targets, for speed. */
#if defined(BROTLI_TZCNT64) && BROTLI_64_BITS && BROTLI_LITTLE_ENDIAN
static BROTLI_INLINE size_t FindMatchLengthWithLimit(const uint8_t* s1,
                                                     const uint8_t* s2,
                                                     size_t limit) {
  const uint8_t *s1_orig = s1;
#if defined(__AVX2__)
  /* Check the first 32 bytes with AVX2 so short matches (< 32 bytes) avoid
     64-byte ZMM loads and cache-line splits. */
  if (limit >= 32) {
    __m256i v1 = _mm256_loadu_si256((const __m256i*)(const void*)s1);
    __m256i v2 = _mm256_loadu_si256((const __m256i*)(const void*)s2);
    uint32_t eq = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v1, v2));
    uint32_t diff = ~eq;
    if (diff != 0) {
      return (size_t)BROTLI_TZCNT64((uint64_t)diff);
    }
    s1 += 32;
    s2 += 32;
    limit -= 32;
  }
#if defined(__AVX512F__) && defined(__AVX512BW__)
  for (; limit >= 64; limit -= 64) {
    __m512i v1 = _mm512_loadu_si512((const void*)s1);
    __m512i v2 = _mm512_loadu_si512((const void*)s2);
    uint64_t diff = ~(uint64_t)_mm512_cmpeq_epi8_mask(v1, v2);
    if (diff != 0) {
      return (size_t)(s1 - s1_orig) + (size_t)BROTLI_TZCNT64(diff);
    }
    s1 += 64;
    s2 += 64;
  }
#endif
  for (; limit >= 32; limit -= 32) {
    __m256i v1 = _mm256_loadu_si256((const __m256i*)(const void*)s1);
    __m256i v2 = _mm256_loadu_si256((const __m256i*)(const void*)s2);
    uint32_t eq = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v1, v2));
    uint32_t diff = ~eq;
    if (diff != 0) {
      return (size_t)(s1 - s1_orig) + (size_t)BROTLI_TZCNT64((uint64_t)diff);
    }
    s1 += 32;
    s2 += 32;
  }
#endif
  for (; limit >= 8; limit -= 8) {
    uint64_t x = BROTLI_UNALIGNED_LOAD64LE(s2) ^
                 BROTLI_UNALIGNED_LOAD64LE(s1);
    s2 += 8;
    if (x != 0) {
      size_t matching_bits = (size_t)BROTLI_TZCNT64(x);
      return (size_t)(s1 - s1_orig) + (matching_bits >> 3);
    }
    s1 += 8;
  }
  while (limit && *s1 == *s2) {
    limit--;
    ++s2;
    ++s1;
  }
  return (size_t)(s1 - s1_orig);
}
#else
static BROTLI_INLINE size_t FindMatchLengthWithLimit(const uint8_t* s1,
                                                     const uint8_t* s2,
                                                     size_t limit) {
  size_t matched = 0;
  const uint8_t* s2_limit = s2 + limit;
  const uint8_t* s2_ptr = s2;
  /* Find out how long the match is. We loop over the data 32 bits at a
     time until we find a 32-bit block that doesn't match; then we find
     the first non-matching bit and use that to calculate the total
     length of the match. */
  while (s2_ptr <= s2_limit - 4 &&
         BrotliUnalignedRead32(s2_ptr) ==
         BrotliUnalignedRead32(s1 + matched)) {
    s2_ptr += 4;
    matched += 4;
  }
  while ((s2_ptr < s2_limit) && (s1[matched] == *s2_ptr)) {
    ++s2_ptr;
    ++matched;
  }
  return matched;
}
#endif

#if defined(__cplusplus) || defined(c_plusplus)
}  /* extern "C" */
#endif

#endif  /* BROTLI_ENC_FIND_MATCH_LENGTH_H_ */
