#ifndef THIRD_PARTY_BROTLI_ENC_MATCHING_TAG_MASK_H_
#define THIRD_PARTY_BROTLI_ENC_MATCHING_TAG_MASK_H_

#include "common/platform.h"

#if defined(__SSE2__) || defined(_M_AMD64) || \
    (defined(_M_IX86) && defined(_M_IX86_FP) && (_M_IX86_FP >= 2))
#define SUPPORTS_SSE_2
#endif

#if defined(SUPPORTS_SSE_2)
#include <immintrin.h>
#endif


static BROTLI_INLINE uint64_t GetMatchingTagMask64(
    const uint8_t tag, const uint8_t* BROTLI_RESTRICT tag_bucket) {
#if defined(__AVX512F__) && defined(__AVX512BW__)
  const __m512i vt = _mm512_set1_epi8((char)tag);
  const __m512i vb = _mm512_loadu_si512((const void*)tag_bucket);
  return (uint64_t)_mm512_cmpeq_epi8_mask(vb, vt);
#elif defined(__AVX2__)
  const __m256i vt = _mm256_set1_epi8((char)tag);
  const __m256i b0 = _mm256_loadu_si256((const __m256i*)(const void*)tag_bucket);
  const __m256i b1 =
      _mm256_loadu_si256((const __m256i*)(const void*)(tag_bucket + 32));
  const uint64_t m0 =
      (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(b0, vt));
  const uint64_t m1 =
      (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(b1, vt));
  return m0 | (m1 << 32);
#elif defined(SUPPORTS_SSE_2)
  const __m128i vt = _mm_set1_epi8((char)tag);
  const __m128i b0 = _mm_loadu_si128((const __m128i*)(const void*)tag_bucket);
  const __m128i b1 =
      _mm_loadu_si128((const __m128i*)(const void*)(tag_bucket + 16));
  const __m128i b2 =
      _mm_loadu_si128((const __m128i*)(const void*)(tag_bucket + 32));
  const __m128i b3 =
      _mm_loadu_si128((const __m128i*)(const void*)(tag_bucket + 48));
  uint64_t m = (uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(b0, vt));
  m |= (uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(b1, vt)) << 16;
  m |= (uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(b2, vt)) << 32;
  m |= (uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(b3, vt)) << 48;
  return m;
#else
  uint64_t matches = 0;
  size_t i;
  for (i = 0; i < 64; ++i) {
    if (tag_bucket[i] == tag) matches |= ((uint64_t)1 << i);
  }
  return matches;
#endif
}

static BROTLI_INLINE uint64_t GetMatchingTagMask(
    size_t chunk_count, const uint8_t tag,
    const uint8_t* BROTLI_RESTRICT tag_bucket, const size_t head) {
  uint64_t matches = 0;
#if defined(__AVX512F__) && defined(__AVX512BW__)
  if (chunk_count == 4) {
    return BrotliRotateRight64(GetMatchingTagMask64(tag, tag_bucket), head);
  }
#endif
#if defined(__AVX2__)
  if (chunk_count == 2) {
    const __m256i vt = _mm256_set1_epi8((char)tag);
    const __m256i vb =
        _mm256_loadu_si256((const __m256i*)(const void*)tag_bucket);
    const uint32_t m =
        (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(vb, vt));
    return BrotliRotateRight32(m, head);
  }
  if (chunk_count == 4) {
    return BrotliRotateRight64(GetMatchingTagMask64(tag, tag_bucket), head);
  }
#endif
#if defined(SUPPORTS_SSE_2)
  const __m128i comparison_mask = _mm_set1_epi8((char)tag);
  size_t i;
  for (i = 0; i < chunk_count && i < 4; i++) {
    const __m128i chunk =
        _mm_loadu_si128((const __m128i*)(const void*)(tag_bucket + 16 * i));
    const __m128i equal_mask = _mm_cmpeq_epi8(chunk, comparison_mask);
    matches |= (uint64_t)_mm_movemask_epi8(equal_mask) << 16 * i;
  }
#else
  const int chunk_size = sizeof(size_t);
  const size_t shift_amount = ((chunk_size * 8) - chunk_size);
  const size_t xFF = ~((size_t)0);
  const size_t x01 = xFF / 0xFF;
  const size_t x80 = x01 << 7;
  const size_t splat_char = tag * x01;
  int i = ((int)chunk_count * 16) - chunk_size;
  BROTLI_DCHECK((sizeof(size_t) == 4) || (sizeof(size_t) == 8));
#if BROTLI_LITTLE_ENDIAN
  const size_t extractMagic = (xFF / 0x7F) >> chunk_size;
  do {
      size_t chunk = BrotliUnalignedReadSizeT(&tag_bucket[i]);
      chunk ^= splat_char;
      chunk = (((chunk | x80) - x01) | chunk) & x80;
      matches <<= chunk_size;
      matches |= (chunk * extractMagic) >> shift_amount;
      i -= chunk_size;
  } while (i >= 0);
#else
  const size_t msb = xFF ^ (xFF >> 1);
  const size_t extractMagic = (msb / 0x1FF) | msb;
  do {
      size_t chunk = BrotliUnalignedReadSizeT(&tag_bucket[i]);
      chunk ^= splat_char;
      chunk = (((chunk | x80) - x01) | chunk) & x80;
      matches <<= chunk_size;
      matches |= ((chunk >> 7) * extractMagic) >> shift_amount;
      i -= chunk_size;
  } while (i >= 0);
#endif
  matches = ~matches;
#endif
  if (chunk_count == 1) return BrotliRotateRight16((uint16_t)matches, head);
  if (chunk_count == 2) return BrotliRotateRight32((uint32_t)matches, head);
  return BrotliRotateRight64(matches, head);
}

#undef SUPPORTS_SSE_2

#endif  // THIRD_PARTY_BROTLI_ENC_MATCHING_TAG_MASK_H_
