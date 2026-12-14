/* NOLINT(build/header_guard) */
/* Copyright 2026 The Brotli Authors. All Rights Reserved.

   Distributed under MIT license.
   See file LICENSE for detail or copy at https://opensource.org/licenses/MIT
*/

/* template parameters: FN, BUCKET_BITS, SLOTS (16 or 32), DICT_MAX_LEN */

/* L3-friendly flat SIMD-tagged hash table for quality 10 zopflification.
   Each bucket stores SLOTS 8-bit hash tags contiguously so AVX2/SSE2 can filter
   candidates in parallel without pointer chasing. */

#define HashZopfliSimd HASHER()
#define BUCKET_SIZE (1u << BUCKET_BITS)
#define SLOTS_MASK (SLOTS - 1u)
#define MASK_ALL \
  ((SLOTS == 32) ? 0xFFFFFFFFu : ((1u << SLOTS) - 1u))

static BROTLI_INLINE size_t FN(HashTypeLength)(void) { return 4; }
static BROTLI_INLINE size_t FN(StoreLookahead)(void) { return 4; }

static BROTLI_INLINE void FN(HashAndTag)(const uint8_t* BROTLI_RESTRICT data,
                                         uint32_t* bucket, uint8_t* tag) {
  const uint32_t h = BROTLI_UNALIGNED_LOAD32LE(data) * kHashMul32;
  *bucket = h >> (32 - BUCKET_BITS);
  /* Reserve 0 to mark empty slots so memset(tags, 0, ...) prepares cleanly. */
  *tag = (uint8_t)((h >> (24 - BUCKET_BITS)) | 1u);
}

typedef struct HashZopfliSimd {
  uint8_t* tags_;   /* uint8_t[BUCKET_SIZE * SLOTS] */
  uint32_t* pos_;   /* uint32_t[BUCKET_SIZE * SLOTS] */
  uint8_t* heads_;  /* uint8_t[BUCKET_SIZE] */
} HashZopfliSimd;

static void FN(Initialize)(
    HasherCommon* common, HashZopfliSimd* BROTLI_RESTRICT self,
    const BrotliEncoderParams* params) {
  BROTLI_UNUSED(params);
  self->tags_ = (uint8_t*)common->extra[0];
  self->pos_ = (uint32_t*)common->extra[1];
  self->heads_ = (uint8_t*)common->extra[2];
}

static void FN(Prepare)(
    HashZopfliSimd* BROTLI_RESTRICT self, BROTLI_BOOL one_shot,
    size_t input_size, const uint8_t* BROTLI_RESTRICT data) {
  BROTLI_UNUSED(one_shot);
  BROTLI_UNUSED(input_size);
  BROTLI_UNUSED(data);
  memset(self->tags_, 0, (size_t)BUCKET_SIZE * SLOTS * sizeof(uint8_t));
  memset(self->heads_, 0, (size_t)BUCKET_SIZE * sizeof(uint8_t));
}

static BROTLI_INLINE void FN(HashMemAllocInBytes)(
    const BrotliEncoderParams* params, BROTLI_BOOL one_shot,
    size_t input_size, size_t* alloc_size) {
  BROTLI_UNUSED(params);
  BROTLI_UNUSED(one_shot);
  BROTLI_UNUSED(input_size);
  alloc_size[0] = (size_t)BUCKET_SIZE * SLOTS * sizeof(uint8_t);
  alloc_size[1] = (size_t)BUCKET_SIZE * SLOTS * sizeof(uint32_t);
  alloc_size[2] = (size_t)BUCKET_SIZE * sizeof(uint8_t);
}

static BROTLI_INLINE void FN(Store)(
    HashZopfliSimd* BROTLI_RESTRICT self, const uint8_t* BROTLI_RESTRICT data,
    const size_t mask, const size_t ix) {
  uint32_t bucket;
  uint8_t tag;
  uint32_t head;
  size_t slot;
  FN(HashAndTag)(&data[ix & mask], &bucket, &tag);
  head = self->heads_[bucket];
  slot = ((size_t)bucket * SLOTS) + head;
  self->tags_[slot] = tag;
  self->pos_[slot] = (uint32_t)ix;
  self->heads_[bucket] = (uint8_t)((head + 1u) & SLOTS_MASK);
}

static BROTLI_INLINE void FN(StoreRange)(
    HashZopfliSimd* BROTLI_RESTRICT self, const uint8_t* BROTLI_RESTRICT data,
    const size_t mask, const size_t ix_start, const size_t ix_end) {
  size_t i = ix_start;
  if (ix_start + 128 <= ix_end) {
    const size_t head_end = ix_end - 64;
    for (; i < head_end; i += 4) {
      FN(Store)(self, data, mask, i);
    }
  }
  for (; i < ix_end; ++i) {
    FN(Store)(self, data, mask, i);
  }
}

static BROTLI_INLINE void FN(StitchToPreviousBlock)(
    HashZopfliSimd* BROTLI_RESTRICT self,
    size_t num_bytes, size_t position, const uint8_t* ringbuffer,
    size_t ringbuffer_mask) {
  if (num_bytes >= 3 && position >= 3) {
    FN(Store)(self, ringbuffer, ringbuffer_mask, position - 3);
    FN(Store)(self, ringbuffer, ringbuffer_mask, position - 2);
    FN(Store)(self, ringbuffer, ringbuffer_mask, position - 1);
  }
}

static BROTLI_INLINE uint32_t FN(TagMatchMask)(
    const uint8_t* BROTLI_RESTRICT bucket_tags, const uint8_t tag) {
#if defined(__AVX2__) && (SLOTS == 32)
  const __m256i vt = _mm256_set1_epi8((char)tag);
  const __m256i vb = _mm256_loadu_si256((const __m256i*)(const void*)bucket_tags);
  return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(vb, vt));
#else
  uint32_t mask = 0;
  size_t i;
  for (i = 0; i < SLOTS; ++i) {
    if (bucket_tags[i] == tag) mask |= (1u << i);
  }
  return mask;
#endif
}

#if defined(__AVX2__) && (SLOTS == 32)
/* Returns the subset of |live| (tag-matched slots of one bucket) whose
   candidates could still beat |best_len|: in-range distance and bytes
   [best_len - 3, best_len] equal to the current position's. Dropping the
   others is exact, the scalar checks would reject them too.
   REQUIRES: best_len >= 3, best_len < max_length, ring_buffer_mask < 2^30. */
static BROTLI_INLINE uint32_t FN(FilterCandidates)(
    const uint8_t* BROTLI_RESTRICT data,
    const uint32_t* BROTLI_RESTRICT b_pos, const uint32_t live,
    const size_t cur_ix, const size_t cur_ix_masked,
    const size_t ring_buffer_mask, const size_t max_backward,
    const size_t best_len) {
  const __m256i vcur = _mm256_set1_epi32((int)(uint32_t)cur_ix);
  const __m256i vsign = _mm256_set1_epi32((int)0x80000000u);
  const __m256i vmaxb = _mm256_set1_epi32(
      (int)((uint32_t)max_backward ^ 0x80000000u));
  const __m256i vone = _mm256_set1_epi32(1);
  const __m256i vrm = _mm256_set1_epi32((int)(uint32_t)ring_buffer_mask);
  const __m256i voff = _mm256_set1_epi32((int)(best_len - 3));
  const __m256i vref = _mm256_set1_epi32((int)BROTLI_UNALIGNED_LOAD32LE(
      &data[cur_ix_masked + best_len - 3]));
  const __m256i vbits = _mm256_setr_epi32(1, 2, 4, 8, 16, 32, 64, 128);
  uint32_t out = 0;
  int g;
  for (g = 0; g < 4; ++g) {
    const uint32_t m8 = (live >> (8 * g)) & 0xFFu;
    if (m8 == 0) continue;
    {
      __m256i vsel = _mm256_cmpeq_epi32(_mm256_and_si256(
          _mm256_set1_epi32((int)m8), vbits), vbits);
      const __m256i vpos = _mm256_loadu_si256(
          (const __m256i*)(const void*)(b_pos + 8 * g));
      const __m256i vback = _mm256_sub_epi32(vcur, vpos);
      const __m256i vvalid = _mm256_cmpgt_epi32(vmaxb,
          _mm256_xor_si256(_mm256_sub_epi32(vback, vone), vsign));
      __m256i vidx, vg, veq;
      vsel = _mm256_and_si256(vsel, vvalid);
      vidx = _mm256_add_epi32(_mm256_and_si256(vpos, vrm), voff);
      vg = _mm256_mask_i32gather_epi32(_mm256_setzero_si256(),
          (const int*)(const void*)data, vidx, vsel, 1);
      veq = _mm256_and_si256(_mm256_cmpeq_epi32(vg, vref), vsel);
      out |= (uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(veq)) << (8 * g);
    }
  }
  return out;
}
#endif

/* Finds the matches of &data[cur_ix & ring_buffer_mask] (strictly increasing
   length) and stores cur_ix in the table.

   If seed_len > 0, the caller guarantees that the seed_len bytes at cur_ix
   equal those at cur_ix - seed_dist (the tail of a longer match found at an
   earlier position). That match is emitted first and the search then only
   looks for longer ones ("seeded search", BROTLI_PARAM_Q10_SEEDED_SEARCH).
   Shorter matches at other distances are not reported, which is why the
   output differs from the unseeded search.
   REQUIRES: seed_len == 0 or 6 <= seed_len < max_length, and
             1 <= seed_dist <= max_backward. */
static BROTLI_INLINE size_t FN(FindAllMatchesSeeded)(
    HashZopfliSimd* BROTLI_RESTRICT self,
    const BrotliEncoderDictionary* dictionary,
    const uint8_t* BROTLI_RESTRICT data,
    const size_t ring_buffer_mask, const size_t cur_ix,
    const size_t max_length, const size_t max_backward,
    const size_t dictionary_distance, const BrotliEncoderParams* params,
    const size_t seed_len, const size_t seed_dist,
    BackwardMatch* matches) {
  BackwardMatch* const orig_matches = matches;
  const size_t cur_ix_masked = cur_ix & ring_buffer_mask;
  size_t best_len = 1;
  uint32_t bucket;
  uint8_t tag;
  FN(HashAndTag)(&data[cur_ix_masked], &bucket, &tag);

  if (seed_len != 0) {
    best_len = seed_len;
    InitBackwardMatch(matches++, seed_dist, seed_len);
  }

  {
    const size_t base = (size_t)bucket * SLOTS;
    uint8_t* BROTLI_RESTRICT b_tags = &self->tags_[base];
    uint32_t* BROTLI_RESTRICT b_pos = &self->pos_[base];
    const uint32_t head = self->heads_[bucket];
    uint32_t raw_mask = FN(TagMatchMask)(b_tags, tag);
#if defined(__AVX2__) && (SLOTS == 32)
    if (seed_len != 0 && (raw_mask & (raw_mask - 1)) != 0 &&
        ring_buffer_mask < (1u << 30)) {
      raw_mask = FN(FilterCandidates)(data, b_pos, raw_mask, cur_ix,
          cur_ix_masked, ring_buffer_mask, max_backward, best_len);
    }
#endif
    if (raw_mask != 0) {
      const uint32_t cur4 = BROTLI_UNALIGNED_LOAD32LE(&data[cur_ix_masked]);
      const uint32_t rot = (SLOTS - head) & SLOTS_MASK;
      /* Candidate slots still to visit, in slot order. Visit newest first:
         rotate so the MSB corresponds to slot (head - 1) & SLOTS_MASK. */
      uint32_t live = raw_mask;
      while (live != 0 && best_len < max_length) {
        const uint32_t rmask = ((live >> head) | (live << rot)) & MASK_ALL;
#if defined(BROTLI_BSR32)
        const uint32_t bit = BROTLI_BSR32(rmask);
#else
        uint32_t bit = SLOTS - 1u;
        while (((rmask >> bit) & 1u) == 0u) --bit;
#endif
        const size_t slot = (size_t)((bit + head) & SLOTS_MASK);
        const uint32_t backward = (uint32_t)cur_ix - b_pos[slot];
        live &= ~(1u << slot);
        if (backward == 0 || (size_t)backward > max_backward) continue;
        {
          const size_t prev_ix = ((size_t)cur_ix - (size_t)backward) & ring_buffer_mask;
          if (data[cur_ix_masked + best_len] != data[prev_ix + best_len] ||
              BROTLI_UNALIGNED_LOAD32LE(&data[prev_ix]) != cur4) {
            continue;
          }
          {
            const size_t len = FindMatchLengthWithLimit(
                &data[prev_ix], &data[cur_ix_masked], max_length);
            if (len > best_len) {
              best_len = len;
              InitBackwardMatch(matches++, (size_t)backward, len);
#if defined(__AVX2__) && (SLOTS == 32)
              if ((live & (live - 1)) != 0 && best_len < max_length &&
                  ring_buffer_mask < (1u << 30)) {
                live = FN(FilterCandidates)(data, b_pos, live, cur_ix,
                    cur_ix_masked, ring_buffer_mask, max_backward, best_len);
              }
#endif
            }
          }
        }
      }
    }
    b_tags[head] = tag;
    b_pos[head] = (uint32_t)cur_ix;
    self->heads_[bucket] = (uint8_t)((head + 1u) & SLOTS_MASK);
  }

  if (best_len < DICT_MAX_LEN) {
    uint32_t dict_matches[BROTLI_MAX_STATIC_DICTIONARY_MATCH_LEN + 1];
    size_t minlen = BROTLI_MAX(size_t, 4, best_len + 1);
    size_t i;
    for (i = 0; i <= BROTLI_MAX_STATIC_DICTIONARY_MATCH_LEN; ++i) {
      dict_matches[i] = kInvalidMatch;
    }
    if (BrotliFindAllStaticDictionaryMatches(dictionary,
        &data[cur_ix_masked], minlen, max_length, &dict_matches[0])) {
      size_t maxlen = BROTLI_MIN(
          size_t, BROTLI_MAX_STATIC_DICTIONARY_MATCH_LEN, max_length);
      size_t l;
      for (l = minlen; l <= maxlen; ++l) {
        uint32_t dict_id = dict_matches[l];
        if (dict_id < kInvalidMatch) {
          size_t distance = dictionary_distance + (dict_id >> 5) + 1;
          if (distance <= params->dist.max_distance) {
            InitDictionaryBackwardMatch(matches++, distance, l, dict_id & 31);
          }
        }
      }
    }
  }
  return (size_t)(matches - orig_matches);
}

static BROTLI_INLINE size_t FN(FindAllMatches)(
    HashZopfliSimd* BROTLI_RESTRICT self,
    const BrotliEncoderDictionary* dictionary,
    const uint8_t* BROTLI_RESTRICT data,
    const size_t ring_buffer_mask, const size_t cur_ix,
    const size_t max_length, const size_t max_backward,
    const size_t dictionary_distance, const BrotliEncoderParams* params,
    BackwardMatch* matches) {
  return FN(FindAllMatchesSeeded)(self, dictionary, data, ring_buffer_mask,
      cur_ix, max_length, max_backward, dictionary_distance, params, 0, 0,
      matches);
}

#undef MASK_ALL
#undef SLOTS_MASK
#undef BUCKET_SIZE
#undef HashZopfliSimd
