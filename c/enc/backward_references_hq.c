/* Copyright 2013 Google Inc. All Rights Reserved.

   Distributed under MIT license.
   See file LICENSE for detail or copy at https://opensource.org/licenses/MIT
*/

/* Function to find backward reference copies. */

#include "backward_references_hq.h"

#include "backward_references.h"
#include "common/constants.h"
#include "common/context.h"
#include "common/platform.h"
#include "command.h"
#include "compound_dictionary.h"
#include "encoder_dict.h"
#include "fast_log.h"
#include "find_match_length.h"
#include "hash.h"
#include "literal_cost.h"
#include "memory.h"
#include "params.h"
#include "quality.h"

#if defined(__AVX2__)
#include <immintrin.h>
#endif

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

/* BrotliCalculateDistanceCodeLimit(BROTLI_MAX_ALLOWED_DISTANCE, 3, 120). */
#define BROTLI_MAX_EFFECTIVE_DISTANCE_ALPHABET_SIZE 544

static const float kInfinity = 1.7e38f;  /* ~= 2 ^ 127 */

static const BROTLI_MODEL("small") uint32_t kDistanceCacheIndex[] = {
  0, 1, 2, 3, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1,
};
static const BROTLI_MODEL("small") int kDistanceCacheOffset[] = {
  0, 0, 0, 0, -1, 1, -2, 2, -3, 3, -1, 1, -2, 2, -3, 3
};

void BrotliInitZopfliNodes(ZopfliNode* array, size_t length) {
  ZopfliNode stub;
  size_t i;
  stub.length = 1;
  stub.distance = 0;
  stub.dcode_insert_length = 0;
  stub.u.cost = kInfinity;
  for (i = 0; i < length; ++i) array[i] = stub;
}

static BROTLI_INLINE uint32_t ZopfliNodeCopyLength(const ZopfliNode* self) {
  return self->length & 0x1FFFFFF;
}

static BROTLI_INLINE uint32_t ZopfliNodeLengthCode(const ZopfliNode* self) {
  const uint32_t modifier = self->length >> 25;
  return ZopfliNodeCopyLength(self) + 9u - modifier;
}

static BROTLI_INLINE uint32_t ZopfliNodeCopyDistance(const ZopfliNode* self) {
  return self->distance;
}

static BROTLI_INLINE uint32_t ZopfliNodeDistanceCode(const ZopfliNode* self) {
  const uint32_t short_code = self->dcode_insert_length >> 27;
  return short_code == 0 ?
      ZopfliNodeCopyDistance(self) + BROTLI_NUM_DISTANCE_SHORT_CODES - 1 :
      short_code - 1;
}

static BROTLI_INLINE uint32_t ZopfliNodeCommandLength(const ZopfliNode* self) {
  return ZopfliNodeCopyLength(self) + (self->dcode_insert_length & 0x7FFFFFF);
}

/* Temporary data for ZopfliCostModelSetFromCommands. */
typedef struct ZopfliCostModelArena {
  uint32_t histogram_literal[BROTLI_NUM_LITERAL_SYMBOLS];
  uint32_t histogram_cmd[BROTLI_NUM_COMMAND_SYMBOLS];
  uint32_t histogram_dist[BROTLI_MAX_EFFECTIVE_DISTANCE_ALPHABET_SIZE];
  float cost_literal[BROTLI_NUM_LITERAL_SYMBOLS];
} ZopfliCostModelArena;

/* Histogram based cost model for zopflification. */
typedef struct ZopfliCostModel {
  /* The insert and copy length symbols. */
  float cost_cmd_[BROTLI_NUM_COMMAND_SYMBOLS];
  float* cost_dist_;
  uint32_t distance_histogram_size;
  /* Cumulative costs of literals per position in the stream. */
  float* literal_costs_;
  float min_cost_cmd_;
  size_t num_bytes_;

  /* Temporary data. */
  union {
    size_t literal_histograms[3 * 256];
    ZopfliCostModelArena arena;
  };
} ZopfliCostModel;

static void InitZopfliCostModel(
    MemoryManager* m, ZopfliCostModel* self, const BrotliDistanceParams* dist,
    size_t num_bytes) {
  self->num_bytes_ = num_bytes;
  self->literal_costs_ = BROTLI_ALLOC(m, float, num_bytes + 2);
  self->cost_dist_ = BROTLI_ALLOC(m, float, dist->alphabet_size_limit);
  self->distance_histogram_size = dist->alphabet_size_limit;
  if (BROTLI_IS_OOM(m)) return;
}

static void CleanupZopfliCostModel(MemoryManager* m, ZopfliCostModel* self) {
  BROTLI_FREE(m, self->literal_costs_);
  BROTLI_FREE(m, self->cost_dist_);
}

static void SetCost(const uint32_t* histogram, size_t histogram_size,
                    BROTLI_BOOL literal_histogram, float* cost) {
  size_t sum = 0;
  size_t missing_symbol_sum;
  float log2sum;
  float missing_symbol_cost;
  size_t i;
  for (i = 0; i < histogram_size; i++) {
    sum += histogram[i];
  }
  log2sum = (float)FastLog2(sum);
  missing_symbol_sum = sum;
  if (!literal_histogram) {
    for (i = 0; i < histogram_size; i++) {
      if (histogram[i] == 0) missing_symbol_sum++;
    }
  }
  missing_symbol_cost = (float)FastLog2(missing_symbol_sum) + 2;
  for (i = 0; i < histogram_size; i++) {
    if (histogram[i] == 0) {
      cost[i] = missing_symbol_cost;
      continue;
    }

    /* Shannon bits for this symbol. */
    cost[i] = log2sum - (float)FastLog2(histogram[i]);

    /* Cannot be coded with less than 1 bit */
    if (cost[i] < 1) cost[i] = 1;
  }
}

static void ZopfliCostModelSetFromCommands(ZopfliCostModel* self,
                                           size_t position,
                                           const uint8_t* ringbuffer,
                                           size_t ringbuffer_mask,
                                           const Command* commands,
                                           size_t num_commands,
                                           size_t last_insert_len) {
  ZopfliCostModelArena* arena = &self->arena;
  size_t pos = position - last_insert_len;
  float min_cost_cmd = kInfinity;
  size_t i;
  float* cost_cmd = self->cost_cmd_;

  memset(arena->histogram_literal, 0, sizeof(arena->histogram_literal));
  memset(arena->histogram_cmd, 0, sizeof(arena->histogram_cmd));
  memset(arena->histogram_dist, 0, sizeof(arena->histogram_dist));

  for (i = 0; i < num_commands; i++) {
    size_t inslength = commands[i].insert_len_;
    size_t copylength = CommandCopyLen(&commands[i]);
    size_t distcode = commands[i].dist_prefix_ & 0x3FF;
    size_t cmdcode = commands[i].cmd_prefix_;
    size_t j;

    arena->histogram_cmd[cmdcode]++;
    if (cmdcode >= 128) arena->histogram_dist[distcode]++;

    for (j = 0; j < inslength; j++) {
      arena->histogram_literal[ringbuffer[(pos + j) & ringbuffer_mask]]++;
    }

    pos += inslength + copylength;
  }

  SetCost(arena->histogram_literal, BROTLI_NUM_LITERAL_SYMBOLS, BROTLI_TRUE,
          arena->cost_literal);
  SetCost(arena->histogram_cmd, BROTLI_NUM_COMMAND_SYMBOLS, BROTLI_FALSE,
          cost_cmd);
  SetCost(arena->histogram_dist, self->distance_histogram_size, BROTLI_FALSE,
          self->cost_dist_);

  for (i = 0; i < BROTLI_NUM_COMMAND_SYMBOLS; ++i) {
    min_cost_cmd = BROTLI_MIN(float, min_cost_cmd, cost_cmd[i]);
  }
  self->min_cost_cmd_ = min_cost_cmd;

  {
    float* literal_costs = self->literal_costs_;
    float literal_carry = 0.0;
    size_t num_bytes = self->num_bytes_;
    literal_costs[0] = 0.0;
    for (i = 0; i < num_bytes; ++i) {
      literal_carry +=
          arena->cost_literal[ringbuffer[(position + i) & ringbuffer_mask]];
      literal_costs[i + 1] = literal_costs[i] + literal_carry;
      literal_carry -= literal_costs[i + 1] - literal_costs[i];
    }
  }
}

static void ZopfliCostModelSetFromLiteralCosts(ZopfliCostModel* self,
                                               size_t position,
                                               const uint8_t* ringbuffer,
                                               size_t ringbuffer_mask) {
  float* literal_costs = self->literal_costs_;
  float literal_carry = 0.0;
  float* cost_dist = self->cost_dist_;
  float* cost_cmd = self->cost_cmd_;
  size_t num_bytes = self->num_bytes_;
  size_t i;
  BrotliEstimateBitCostsForLiterals(position, num_bytes, ringbuffer_mask,
                                    ringbuffer, self->literal_histograms,
                                    &literal_costs[1]);
  literal_costs[0] = 0.0;
  for (i = 0; i < num_bytes; ++i) {
    literal_carry += literal_costs[i + 1];
    literal_costs[i + 1] = literal_costs[i] + literal_carry;
    literal_carry -= literal_costs[i + 1] - literal_costs[i];
  }
  for (i = 0; i < BROTLI_NUM_COMMAND_SYMBOLS; ++i) {
    cost_cmd[i] = (float)FastLog2(11 + (uint32_t)i);
  }
  for (i = 0; i < self->distance_histogram_size; ++i) {
    cost_dist[i] = (float)FastLog2(20 + (uint32_t)i);
  }
  self->min_cost_cmd_ = (float)FastLog2(11);
}

static void ZopfliCostModelCalibrateFastQ10(
    MemoryManager* m, ZopfliCostModel* self, size_t position,
    const uint8_t* ringbuffer, size_t ringbuffer_mask,
    ContextLut literal_context_lut, const BrotliEncoderParams* params,
    const int* dist_cache) {
  const size_t num_bytes = self->num_bytes_;
  if (num_bytes < 4096) {
    ZopfliCostModelSetFromLiteralCosts(self, position, ringbuffer,
                                       ringbuffer_mask);
    return;
  }
  {
    BrotliEncoderParams cal_params = *params;
    Hasher cal_hasher;
    int tmp_dc[BROTLI_NUM_DISTANCE_SHORT_CODES] = {0};
    size_t tmp_ins = 0;
    size_t tmp_ncmds = 0;
    size_t tmp_nlits = 0;
    Command* tmp_cmds = BROTLI_ALLOC(m, Command, num_bytes / 2 + 16);
    tmp_dc[0] = dist_cache[0];
    tmp_dc[1] = dist_cache[1];
    tmp_dc[2] = dist_cache[2];
    tmp_dc[3] = dist_cache[3];
    if (BROTLI_IS_OOM(m) || BROTLI_IS_NULL(tmp_cmds)) {
      ZopfliCostModelSetFromLiteralCosts(self, position, ringbuffer,
                                         ringbuffer_mask);
      return;
    }
    cal_params.quality = 5;
    cal_params.size_hint = 0;
    cal_params.base64_mode = 0;
    ChooseHasher(&cal_params, &cal_params.hasher);
    HasherInit(&cal_hasher);
    HasherSetup(m, &cal_hasher, &cal_params, ringbuffer, position, num_bytes,
                BROTLI_TRUE);
    if (BROTLI_IS_OOM(m)) {
      DestroyHasher(m, &cal_hasher);
      BROTLI_FREE(m, tmp_cmds);
      ZopfliCostModelSetFromLiteralCosts(self, position, ringbuffer,
                                         ringbuffer_mask);
      return;
    }
    BrotliCreateBackwardReferences(
        num_bytes, position, ringbuffer, ringbuffer_mask, literal_context_lut,
        &cal_params, &cal_hasher, tmp_dc, &tmp_ins, tmp_cmds, &tmp_ncmds,
        &tmp_nlits);
    DestroyHasher(m, &cal_hasher);
    if (tmp_ncmds >= 16) {
      size_t i;
      ZopfliCostModelSetFromCommands(self, position, ringbuffer, ringbuffer_mask,
                                     tmp_cmds, tmp_ncmds, 0);
      for (i = 0; i < BROTLI_NUM_COMMAND_SYMBOLS; ++i) {
        if (self->arena.histogram_cmd[i] == 0) {
          float cap = (float)FastLog2(11 + (uint32_t)i) + 2.0f;
          if (self->cost_cmd_[i] > cap) self->cost_cmd_[i] = cap;
        }
        self->min_cost_cmd_ = BROTLI_MIN(float, self->min_cost_cmd_, self->cost_cmd_[i]);
      }
      for (i = 0; i < self->distance_histogram_size; ++i) {
        if (self->arena.histogram_dist[i] == 0) {
          float cap = (float)FastLog2(20 + (uint32_t)i) + 2.0f;
          if (self->cost_dist_[i] > cap) self->cost_dist_[i] = cap;
        }
      }
    } else {
      ZopfliCostModelSetFromLiteralCosts(self, position, ringbuffer,
                                         ringbuffer_mask);
    }
    BROTLI_FREE(m, tmp_cmds);
  }
}

static BROTLI_INLINE float ZopfliCostModelGetCommandCost(
    const ZopfliCostModel* self, uint16_t cmdcode) {
  return self->cost_cmd_[cmdcode];
}

static BROTLI_INLINE float ZopfliCostModelGetDistanceCost(
    const ZopfliCostModel* self, size_t distcode) {
  return self->cost_dist_[distcode];
}

static BROTLI_INLINE float ZopfliCostModelGetLiteralCosts(
    const ZopfliCostModel* self, size_t from, size_t to) {
  return self->literal_costs_[to] - self->literal_costs_[from];
}

static BROTLI_INLINE float ZopfliCostModelGetMinCostCmd(
    const ZopfliCostModel* self) {
  return self->min_cost_cmd_;
}

/* REQUIRES: len >= 2, start_pos <= pos */
/* REQUIRES: cost < kInfinity, nodes[start_pos].cost < kInfinity */
/* Maintains the "ZopfliNode array invariant". */
static BROTLI_INLINE void UpdateZopfliNode(ZopfliNode* nodes, size_t pos,
    size_t start_pos, size_t len, size_t len_code, size_t dist,
    size_t short_code, float cost) {
  ZopfliNode* next = &nodes[pos + len];
  next->length = (uint32_t)(len | ((len + 9u - len_code) << 25));
  next->distance = (uint32_t)dist;
  next->dcode_insert_length = (uint32_t)(
      (short_code << 27) | (pos - start_pos));
  next->u.cost = cost;
}

typedef struct PosData {
  size_t pos;
  int distance_cache[4];
  float costdiff;
  float cost;
} PosData;

/* Maintains the smallest 8 cost difference together with their positions */
typedef struct StartPosQueue {
  PosData q_[8];
  size_t idx_;
} StartPosQueue;

static BROTLI_INLINE void InitStartPosQueue(StartPosQueue* self) {
  self->idx_ = 0;
}

static size_t StartPosQueueSize(const StartPosQueue* self) {
  return BROTLI_MIN(size_t, self->idx_, 8);
}

static void StartPosQueuePush(StartPosQueue* self, const PosData* posdata) {
  size_t offset = ~(self->idx_++) & 7;
  size_t len = StartPosQueueSize(self);
  size_t i;
  PosData* q = self->q_;
  q[offset] = *posdata;
  /* Restore the sorted order. In the list of |len| items at most |len - 1|
     adjacent element comparisons / swaps are required. */
  for (i = 1; i < len; ++i) {
    if (q[offset & 7].costdiff > q[(offset + 1) & 7].costdiff) {
      BROTLI_SWAP(PosData, q, offset & 7, (offset + 1) & 7);
    }
    ++offset;
  }
}

static const PosData* StartPosQueueAt(const StartPosQueue* self, size_t k) {
  return &self->q_[(k - self->idx_) & 7];
}

/* Returns the minimum possible copy length that can improve the cost of any */
/* future position. */
static size_t ComputeMinimumCopyLength(const float start_cost,
                                       const ZopfliNode* nodes,
                                       const size_t num_bytes,
                                       const size_t pos) {
  /* Compute the minimum possible cost of reaching any future position. */
  float min_cost = start_cost;
  size_t len = 2;
  size_t next_len_bucket = 4;
  size_t next_len_offset = 10;
  while (pos + len <= num_bytes && nodes[pos + len].u.cost <= min_cost) {
    /* We already reached (pos + len) with no more cost than the minimum
       possible cost of reaching anything from this pos, so there is no point in
       looking for lengths <= len. */
    ++len;
    if (len == next_len_offset) {
      /* We reached the next copy length code bucket, so we add one more
         extra bit to the minimum cost. */
      min_cost += 1.0f;
      next_len_offset += next_len_bucket;
      next_len_bucket *= 2;
    }
  }
  return len;
}

/* REQUIRES: nodes[pos].cost < kInfinity
   REQUIRES: nodes[0..pos] satisfies that "ZopfliNode array invariant". */
static uint32_t ComputeDistanceShortcut(const size_t block_start,
                                        const size_t pos,
                                        const size_t max_backward_limit,
                                        const size_t gap,
                                        const ZopfliNode* nodes) {
  const size_t c_len = ZopfliNodeCopyLength(&nodes[pos]);
  const size_t i_len = nodes[pos].dcode_insert_length & 0x7FFFFFF;
  const size_t dist = ZopfliNodeCopyDistance(&nodes[pos]);
  /* Since |block_start + pos| is the end position of the command, the copy part
     starts from |block_start + pos - c_len|. Distances that are greater than
     this or greater than |max_backward_limit| + |gap| are static dictionary
     references, and do not update the last distances.
     Also distance code 0 (last distance) does not update the last distances. */
  if (pos == 0) {
    return 0;
  } else if (dist + c_len <= block_start + pos + gap &&
             dist <= max_backward_limit + gap &&
             ZopfliNodeDistanceCode(&nodes[pos]) > 0) {
    return (uint32_t)pos;
  } else {
    return nodes[pos - c_len - i_len].u.shortcut;
  }
}

/* Fills in dist_cache[0..3] with the last four distances (as defined by
   Section 4. of the Spec) that would be used at (block_start + pos) if we
   used the shortest path of commands from block_start, computed from
   nodes[0..pos]. The last four distances at block_start are in
   starting_dist_cache[0..3].
   REQUIRES: nodes[pos].cost < kInfinity
   REQUIRES: nodes[0..pos] satisfies that "ZopfliNode array invariant". */
static void ComputeDistanceCache(const size_t pos,
                                 const int* starting_dist_cache,
                                 const ZopfliNode* nodes,
                                 int* dist_cache) {
  int idx = 0;
  size_t p = nodes[pos].u.shortcut;
  while (idx < 4 && p > 0) {
    const size_t i_len = nodes[p].dcode_insert_length & 0x7FFFFFF;
    const size_t c_len = ZopfliNodeCopyLength(&nodes[p]);
    const size_t dist = ZopfliNodeCopyDistance(&nodes[p]);
    dist_cache[idx++] = (int)dist;
    /* Because of prerequisite, p >= c_len + i_len >= 2. */
    p = nodes[p - c_len - i_len].u.shortcut;
  }
  for (; idx < 4; ++idx) {
    dist_cache[idx] = *starting_dist_cache++;
  }
}

/* Maintains "ZopfliNode array invariant" and pushes node to the queue, if it
   is eligible. */
static void EvaluateNode(
    const size_t block_start, const size_t pos, const size_t max_backward_limit,
    const size_t gap, const int* starting_dist_cache,
    const ZopfliCostModel* model, StartPosQueue* queue, ZopfliNode* nodes) {
  /* Save cost, because ComputeDistanceCache invalidates it. */
  float node_cost = nodes[pos].u.cost;
  nodes[pos].u.shortcut = ComputeDistanceShortcut(
      block_start, pos, max_backward_limit, gap, nodes);
  if (node_cost <= ZopfliCostModelGetLiteralCosts(model, 0, pos)) {
    PosData posdata;
    posdata.pos = pos;
    posdata.cost = node_cost;
    posdata.costdiff = node_cost -
        ZopfliCostModelGetLiteralCosts(model, 0, pos);
    ComputeDistanceCache(
        pos, starting_dist_cache, nodes, posdata.distance_cache);
    StartPosQueuePush(queue, &posdata);
  }
}

/* Returns longest copy length. */
static size_t UpdateNodes(
    const size_t num_bytes, const size_t block_start, const size_t pos,
    const uint8_t* ringbuffer, const size_t ringbuffer_mask,
    const BrotliEncoderParams* params, const size_t max_backward_limit,
    const int* starting_dist_cache, const size_t num_matches,
    const BackwardMatch* matches, const ZopfliCostModel* model,
    StartPosQueue* queue, ZopfliNode* nodes) {
  const size_t stream_offset = params->stream_offset;
  const size_t cur_ix = block_start + pos;
  const size_t cur_ix_masked = cur_ix & ringbuffer_mask;
  const size_t max_distance = BROTLI_MIN(size_t, cur_ix, max_backward_limit);
  const size_t dictionary_start = BROTLI_MIN(size_t,
      cur_ix + stream_offset, max_backward_limit);
  const size_t max_len = num_bytes - pos;
  const size_t max_zopfli_len = MaxZopfliLen(params);
  const size_t max_iters = MaxZopfliCandidates(params);
  size_t min_len;
  size_t result = 0;
  size_t k;
  const CompoundDictionary* addon = &params->dictionary.compound;
  size_t gap = addon->total_size;

  EvaluateNode(block_start + stream_offset, pos, max_backward_limit, gap,
      starting_dist_cache, model, queue, nodes);

  {
    const PosData* posdata = StartPosQueueAt(queue, 0);
    float min_cost = (posdata->cost + ZopfliCostModelGetMinCostCmd(model) +
        ZopfliCostModelGetLiteralCosts(model, posdata->pos, pos));
    min_len = ComputeMinimumCopyLength(min_cost, nodes, num_bytes, pos);
  }

  /* Go over the command starting positions in order of increasing cost
     difference. */
  for (k = 0; k < max_iters && k < StartPosQueueSize(queue); ++k) {
    const PosData* posdata = StartPosQueueAt(queue, k);
    const size_t start = posdata->pos;
    const uint16_t inscode = GetInsertLengthCode(pos - start);
    const float start_costdiff = posdata->costdiff;
    const float base_cost = start_costdiff + (float)GetInsertExtra(inscode) +
        ZopfliCostModelGetLiteralCosts(model, 0, pos);

    /* Look for last distance matches using the distance cache from this
       starting position. */
    size_t best_len = min_len - 1;
    size_t j = 0;
    for (; j < BROTLI_NUM_DISTANCE_SHORT_CODES && best_len < max_len; ++j) {
      const size_t idx = kDistanceCacheIndex[j];
      const size_t backward =
          (size_t)(posdata->distance_cache[idx] + kDistanceCacheOffset[j]);
      size_t prev_ix = cur_ix - backward;
      size_t len = 0;
      uint8_t continuation = ringbuffer[cur_ix_masked + best_len];
      if (cur_ix_masked + best_len > ringbuffer_mask) {
        break;
      }
      if (BROTLI_PREDICT_FALSE(backward > dictionary_start + gap)) {
        /* Word dictionary -> ignore. */
        continue;
      }
      if (backward <= max_distance) {
        /* Regular backward reference. */
        if (prev_ix >= cur_ix) {
          continue;
        }

        prev_ix &= ringbuffer_mask;
        if (prev_ix + best_len > ringbuffer_mask ||
            continuation != ringbuffer[prev_ix + best_len]) {
          continue;
        }
        len = FindMatchLengthWithLimit(&ringbuffer[prev_ix],
                                       &ringbuffer[cur_ix_masked],
                                       max_len);
      } else if (backward > dictionary_start) {
        size_t d = 0;
        size_t offset;
        size_t limit;
        const uint8_t* source;
        offset = dictionary_start + 1 + addon->total_size - 1;
        while (offset >= backward + addon->chunk_offsets[d + 1]) d++;
        source = addon->chunk_source[d];
        offset = offset - addon->chunk_offsets[d] - backward;
        limit = addon->chunk_offsets[d + 1] - addon->chunk_offsets[d] - offset;
        limit = limit > max_len ? max_len : limit;
        if (best_len >= limit ||
            continuation != source[offset + best_len]) {
          continue;
        }
        len = FindMatchLengthWithLimit(&source[offset],
                                       &ringbuffer[cur_ix_masked],
                                       limit);
      } else {
        /* "Gray" area. It is addressable by decoder, but this encoder
           instance does not have that data -> should not touch it. */
        continue;
      }
      {
        const float dist_cost = base_cost +
            ZopfliCostModelGetDistanceCost(model, j);
        size_t l;
        for (l = best_len + 1; l <= len; ++l) {
          const uint16_t copycode = GetCopyLengthCode(l);
          const uint16_t cmdcode =
              CombineLengthCodes(inscode, copycode, j == 0);
          const float cost = (cmdcode < 128 ? base_cost : dist_cost) +
              (float)GetCopyExtra(copycode) +
              ZopfliCostModelGetCommandCost(model, cmdcode);
          if (cost < nodes[pos + l].u.cost) {
            UpdateZopfliNode(nodes, pos, start, l, l, backward, j + 1, cost);
            result = BROTLI_MAX(size_t, result, l);
          }
          best_len = l;
        }
      }
    }

    /* At higher iterations look only for new last distance matches, since
       looking only for new command start positions with the same distances
       does not help much. */
    if (k >= 2) continue;

    {
      /* Loop through all possible copy lengths at this position. */
      size_t len = min_len;
      for (j = 0; j < num_matches; ++j) {
        BackwardMatch match = matches[j];
        size_t dist = match.distance;
        BROTLI_BOOL is_dictionary_match =
            TO_BROTLI_BOOL(dist > dictionary_start + gap);
        /* We already tried all possible last distance matches, so we can use
           normal distance code here. */
        size_t dist_code = dist + BROTLI_NUM_DISTANCE_SHORT_CODES - 1;
        uint16_t dist_symbol;
        uint32_t distextra;
        uint32_t distnumextra;
        float dist_cost;
        size_t max_match_len;
        PrefixEncodeCopyDistance(
            dist_code, params->dist.num_direct_distance_codes,
            params->dist.distance_postfix_bits, &dist_symbol, &distextra);
        distnumextra = dist_symbol >> 10;
        dist_cost = base_cost + (float)distnumextra +
            ZopfliCostModelGetDistanceCost(model, dist_symbol & 0x3FF);

        /* Try all copy lengths up until the maximum copy length corresponding
           to this distance. If the distance refers to the static dictionary, or
           the maximum length is long enough, try only one maximum length. */
        max_match_len = BackwardMatchLength(&match);
        if (len < max_match_len &&
            (is_dictionary_match || max_match_len > max_zopfli_len)) {
          len = max_match_len;
        }
        for (; len <= max_match_len; ++len) {
          const size_t len_code =
              is_dictionary_match ? BackwardMatchLengthCode(&match) : len;
          const uint16_t copycode = GetCopyLengthCode(len_code);
          const uint16_t cmdcode = CombineLengthCodes(inscode, copycode, 0);
          const float cost = dist_cost + (float)GetCopyExtra(copycode) +
              ZopfliCostModelGetCommandCost(model, cmdcode);
          if (cost < nodes[pos + len].u.cost) {
            UpdateZopfliNode(nodes, pos, start, len, len_code, dist, 0, cost);
            result = BROTLI_MAX(size_t, result, len);
          }
        }
      }
    }
  }
  return result;
}

static size_t ComputeShortestPathFromNodes(size_t num_bytes,
    ZopfliNode* nodes) {
  size_t index = num_bytes;
  size_t num_commands = 0;
  while ((nodes[index].dcode_insert_length & 0x7FFFFFF) == 0 &&
      nodes[index].length == 1) --index;
  nodes[index].u.next = BROTLI_UINT32_MAX;
  while (index != 0) {
    size_t len = ZopfliNodeCommandLength(&nodes[index]);
    index -= len;
    nodes[index].u.next = (uint32_t)len;
    num_commands++;
  }
  return num_commands;
}

/* REQUIRES: nodes != NULL and len(nodes) >= num_bytes + 1 */
void BrotliZopfliCreateCommands(const size_t num_bytes,
    const size_t block_start, const ZopfliNode* nodes, int* dist_cache,
    size_t* last_insert_len, const BrotliEncoderParams* params,
    Command* commands, size_t* num_literals) {
  const size_t stream_offset = params->stream_offset;
  const size_t max_backward_limit = BROTLI_MAX_BACKWARD_LIMIT(params->lgwin);
  size_t pos = 0;
  uint32_t offset = nodes[0].u.next;
  size_t i;
  size_t gap = params->dictionary.compound.total_size;
  for (i = 0; offset != BROTLI_UINT32_MAX; i++) {
    const ZopfliNode* next = &nodes[pos + offset];
    size_t copy_length = ZopfliNodeCopyLength(next);
    size_t insert_length = next->dcode_insert_length & 0x7FFFFFF;
    pos += insert_length;
    offset = next->u.next;
    if (i == 0) {
      insert_length += *last_insert_len;
      *last_insert_len = 0;
    }
    {
      size_t distance = ZopfliNodeCopyDistance(next);
      size_t len_code = ZopfliNodeLengthCode(next);
      size_t dictionary_start = BROTLI_MIN(size_t,
          block_start + pos + stream_offset, max_backward_limit);
      BROTLI_BOOL is_dictionary =
          TO_BROTLI_BOOL(distance > dictionary_start + gap);
      size_t dist_code = ZopfliNodeDistanceCode(next);
      InitCommand(&commands[i], &params->dist, insert_length,
          copy_length, (int)len_code - (int)copy_length, dist_code);

      if (!is_dictionary && dist_code > 0) {
        dist_cache[3] = dist_cache[2];
        dist_cache[2] = dist_cache[1];
        dist_cache[1] = dist_cache[0];
        dist_cache[0] = (int)distance;
      }
    }

    *num_literals += insert_length;
    pos += copy_length;
  }
  *last_insert_len += num_bytes - pos;
}

static BROTLI_INLINE size_t ComputeMinCopyLenSoA(
    const float start_cost, const float* BROTLI_RESTRICT costs,
    const size_t num_bytes, const size_t pos);

static BROTLI_INLINE size_t RelaxRingMatchQ10(
    ZopfliNode* BROTLI_RESTRICT nodes, float* BROTLI_RESTRICT costs,
    size_t i, size_t start, size_t best_len, size_t len, size_t backward,
    size_t j, uint16_t inscode, float base_cost, float dist_cost,
    size_t max_zopfli_len,
    const float* BROTLI_RESTRICT cmd_row,
    const float* BROTLI_RESTRICT last_row,
    const float* BROTLI_RESTRICT cost_cmd);

static BROTLI_INLINE void EvaluateNodeSoA(
    const size_t block_start, const size_t pos, const size_t max_backward_limit,
    const int* starting_dist_cache, const ZopfliCostModel* model,
    const float* BROTLI_RESTRICT costs, StartPosQueue* queue,
    ZopfliNode* nodes) {
  const float node_cost = costs[pos];
  nodes[pos].u.shortcut = ComputeDistanceShortcut(
      block_start, pos, max_backward_limit, 0, nodes);
  if (node_cost <= model->literal_costs_[pos]) {
    PosData posdata;
    posdata.pos = pos;
    posdata.cost = node_cost;
    posdata.costdiff = node_cost - model->literal_costs_[pos];
    ComputeDistanceCache(
        pos, starting_dist_cache, nodes, posdata.distance_cache);
    StartPosQueuePush(queue, &posdata);
  }
}

static size_t ZopfliIterateFastQ11(size_t num_bytes, size_t position,
    const uint8_t* ringbuffer, size_t ringbuffer_mask,
    const BrotliEncoderParams* params, const int* dist_cache,
    const ZopfliCostModel* model, const uint32_t* num_matches,
    const BackwardMatch* matches, float* BROTLI_RESTRICT costs,
    ZopfliNode* nodes) {
  const size_t stream_offset = params->stream_offset;
  const size_t max_backward_limit = BROTLI_MAX_BACKWARD_LIMIT(params->lgwin);
  const size_t max_zopfli_len = MAX_ZOPFLI_LEN_QUALITY_11;
  const size_t max_iters = MaxZopfliCandidates(params);
  const float* BROTLI_RESTRICT lit_costs = model->literal_costs_;
  const float min_cost_cmd = model->min_cost_cmd_;
  const float* BROTLI_RESTRICT cost_dist = model->cost_dist_;
  const float* BROTLI_RESTRICT cost_cmd = model->cost_cmd_;
  const uint32_t ndirect = params->dist.num_direct_distance_codes;
  const uint32_t npostfix = params->dist.distance_postfix_bits;
  float (*cmd_cost_tbl)[MAX_ZOPFLI_LEN_QUALITY_11 + 16] =
      (float (*)[MAX_ZOPFLI_LEN_QUALITY_11 + 16])(costs + num_bytes + 32);
  float (*last_cmd_tbl)[MAX_ZOPFLI_LEN_QUALITY_11 + 16] = cmd_cost_tbl + 24;
  float* match_dcost = (float*)(last_cmd_tbl + 24);
  StartPosQueue queue;
  size_t cur_match_pos = 0;
  size_t i;

  for (i = 0; i < num_bytes + 32; ++i) costs[i] = kInfinity;
  costs[0] = 0.0f;
  nodes[0].length = 0;
  nodes[0].u.cost = 0;
  InitStartPosQueue(&queue);

  {
    uint16_t ic;
    size_t l;
    for (ic = 0; ic < 24; ++ic) {
      cmd_cost_tbl[ic][0] = cmd_cost_tbl[ic][1] = 0.0f;
      last_cmd_tbl[ic][0] = last_cmd_tbl[ic][1] = 0.0f;
      for (l = max_zopfli_len + 1; l < max_zopfli_len + 16; ++l) {
        cmd_cost_tbl[ic][l] = 0.0f;
        last_cmd_tbl[ic][l] = 0.0f;
      }
      for (l = 2; l <= max_zopfli_len; ++l) {
        const uint16_t cc = GetCopyLengthCode(l);
        const float cext = (float)GetCopyExtra(cc);
        const uint16_t cmd0 = CombineLengthCodes(ic, cc, 0);
        const uint16_t cmd1 = CombineLengthCodes(ic, cc, 1);
        cmd_cost_tbl[ic][l] = cext + cost_cmd[cmd0];
        last_cmd_tbl[ic][l] =
            cext + cost_cmd[cmd1] + (cmd1 < 128 ? 0.0f : cost_dist[0]);
      }
    }
  }

  for (i = 0; i + 3 < num_bytes; ++i) {
    const size_t pos = position + i;
    const size_t cur_ix_masked = pos & ringbuffer_mask;
    const size_t max_distance = BROTLI_MIN(size_t, pos, max_backward_limit);
    const size_t dictionary_start =
        BROTLI_MIN(size_t, pos + stream_offset, max_backward_limit);
    const size_t max_len = num_bytes - i;
    const size_t n_m = num_matches[i];
    const BackwardMatch* BROTLI_RESTRICT cur_matches = &matches[cur_match_pos];
    size_t result = 0;
    size_t min_len;
    size_t k;
    size_t qsize;
    /* Start candidates at one position mostly share a last-distance cache.
       The 16 probes depend only on that cache, the position and min_len, so
       their accepted (code, old best, length) triples are kept per distinct
       cache and replayed for later candidates. */
    size_t memo_cnt;
    int memo_dc[8][4];
    uint8_t memo_n[8];
    uint8_t memo_j[8][16];
    uint32_t memo_old[8][16];
    uint32_t memo_len[8][16];

    EvaluateNodeSoA(position + stream_offset, i, max_backward_limit,
                    dist_cache, model, costs, &queue, nodes);

    {
      const PosData* posdata0 = StartPosQueueAt(&queue, 0);
      const float min_cost = (posdata0->cost + min_cost_cmd) +
          (lit_costs[i] - lit_costs[posdata0->pos]);
      min_len = ComputeMinCopyLenSoA(min_cost, costs, num_bytes, i);
    }

    qsize = BROTLI_MIN(size_t, max_iters, StartPosQueueSize(&queue));
    memo_cnt = 0;
    for (k = 0; k < qsize; ++k) {
      const PosData* posdata = StartPosQueueAt(&queue, k);
      const size_t start = posdata->pos;
      const uint16_t inscode = GetInsertLengthCode(i - start);
      const float base_cost =
          posdata->costdiff + (float)GetInsertExtra(inscode) + lit_costs[i];
      size_t best_len = min_len - 1;
      const int d0 = posdata->distance_cache[0];
      const int d1 = posdata->distance_cache[1];
      const int d2 = posdata->distance_cache[2];
      const int d3 = posdata->distance_cache[3];
      const int dc16[16] = {
        d0, d1, d2, d3,
        d0 - 1, d0 + 1, d0 - 2, d0 + 2, d0 - 3, d0 + 3,
        d1 - 1, d1 + 1, d1 - 2, d1 + 2, d1 - 3, d1 + 3
      };

      /* 16 distance-ring probes (SIMD continuation pre-filter when non-wrapping). */
      size_t memo_hit = memo_cnt;
      if (BROTLI_PREDICT_TRUE(pos <= ringbuffer_mask && best_len < max_len)) {
        for (memo_hit = 0; memo_hit < memo_cnt; ++memo_hit) {
          if (memo_dc[memo_hit][0] == d0 && memo_dc[memo_hit][1] == d1 &&
              memo_dc[memo_hit][2] == d2 && memo_dc[memo_hit][3] == d3) break;
        }
      }
      if (memo_hit < memo_cnt) {
        size_t e;
        for (e = 0; e < memo_n[memo_hit]; ++e) {
          const size_t j = memo_j[memo_hit][e];
          const size_t r = RelaxRingMatchQ10(
              nodes, costs, i, start, memo_old[memo_hit][e],
              memo_len[memo_hit][e], (size_t)dc16[j], j, inscode,
              base_cost, base_cost + cost_dist[j], max_zopfli_len,
              cmd_cost_tbl[inscode], last_cmd_tbl[inscode], cost_cmd);
          result = BROTLI_MAX(size_t, result, r);
        }
      } else if (BROTLI_PREDICT_TRUE(pos <= ringbuffer_mask && best_len < max_len)) {
        const size_t init_best = best_len;
        const size_t memo_ix = memo_cnt++;
        memo_dc[memo_ix][0] = d0;
        memo_dc[memo_ix][1] = d1;
        memo_dc[memo_ix][2] = d2;
        memo_dc[memo_ix][3] = d3;
        memo_n[memo_ix] = 0;
        const uint8_t* cont_ptr = ringbuffer + pos + init_best;
        const uint8_t cont = ringbuffer[cur_ix_masked + init_best];
        const size_t lim = BROTLI_MIN(size_t, max_distance, pos);
        uint32_t hit_mask = 0;
#if defined(__AVX2__)
        {
          const __m256i vmax_u =
              _mm256_set1_epi32((int)(uint32_t)lim ^ (int)0x80000000u);
          const __m256i vsign = _mm256_set1_epi32((int)0x80000000u);
          const __m256i vone = _mm256_set1_epi32(1);
          __m256i vd0 = _mm256_loadu_si256((const __m256i*)(const void*)&dc16[0]);
          __m256i vd1 = _mm256_loadu_si256((const __m256i*)(const void*)&dc16[8]);
          __m256i vm0 = _mm256_cmpgt_epi32(
              vmax_u, _mm256_xor_si256(_mm256_sub_epi32(vd0, vone), vsign));
          __m256i vm1 = _mm256_cmpgt_epi32(
              vmax_u, _mm256_xor_si256(_mm256_sub_epi32(vd1, vone), vsign));
          vd0 = _mm256_and_si256(vd0, vm0);
          vd1 = _mm256_and_si256(vd1, vm1);
          int safe_d[16];
          _mm256_storeu_si256((__m256i*)(void*)&safe_d[0], vd0);
          _mm256_storeu_si256((__m256i*)(void*)&safe_d[8], vd1);
          uint32_t m0 = (uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(vm0));
          uint32_t m1 = (uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(vm1));
          uint32_t valid_mask = m0 | (m1 << 8);
          __m128i vc = _mm_setr_epi8(
              (char)cont_ptr[-safe_d[0]], (char)cont_ptr[-safe_d[1]],
              (char)cont_ptr[-safe_d[2]], (char)cont_ptr[-safe_d[3]],
              (char)cont_ptr[-safe_d[4]], (char)cont_ptr[-safe_d[5]],
              (char)cont_ptr[-safe_d[6]], (char)cont_ptr[-safe_d[7]],
              (char)cont_ptr[-safe_d[8]], (char)cont_ptr[-safe_d[9]],
              (char)cont_ptr[-safe_d[10]], (char)cont_ptr[-safe_d[11]],
              (char)cont_ptr[-safe_d[12]], (char)cont_ptr[-safe_d[13]],
              (char)cont_ptr[-safe_d[14]], (char)cont_ptr[-safe_d[15]]);
          hit_mask = (uint32_t)_mm_movemask_epi8(
              _mm_cmpeq_epi8(vc, _mm_set1_epi8((char)cont))) & valid_mask;
        }
#else
        for (size_t j = 0; j < BROTLI_NUM_DISTANCE_SHORT_CODES; ++j) {
          const size_t backward = (size_t)dc16[j];
          if (backward - 1 < lim && cont_ptr[-(ptrdiff_t)backward] == cont) {
            hit_mask |= (1u << j);
          }
        }
#endif
        while (hit_mask && best_len < max_len) {
          const size_t j = (size_t)AbrotliCtz32((uint32_t)hit_mask);
          const size_t backward = (size_t)dc16[j];
          const size_t prev_ix = pos - backward;
          hit_mask &= hit_mask - 1;
          if (best_len != init_best &&
              ringbuffer[cur_ix_masked + best_len] != ringbuffer[prev_ix + best_len]) {
            continue;
          }
          {
            const size_t len = FindMatchLengthWithLimit(
                &ringbuffer[prev_ix], &ringbuffer[cur_ix_masked], max_len);
            if (len > best_len) {
              const size_t r = RelaxRingMatchQ10(
                  nodes, costs, i, start, best_len, len, backward, j, inscode,
                  base_cost, base_cost + cost_dist[j], max_zopfli_len,
                  cmd_cost_tbl[inscode], last_cmd_tbl[inscode], cost_cmd);
              result = BROTLI_MAX(size_t, result, r);
              memo_j[memo_ix][memo_n[memo_ix]] = (uint8_t)j;
              memo_old[memo_ix][memo_n[memo_ix]] = (uint32_t)best_len;
              memo_len[memo_ix][memo_n[memo_ix]] = (uint32_t)len;
              memo_n[memo_ix]++;
              best_len = len;
            }
          }
        }
      } else {
        for (size_t j = 0; j < BROTLI_NUM_DISTANCE_SHORT_CODES && best_len < max_len; ++j) {
          const size_t backward = (size_t)dc16[j];
          if (backward - 1 >= max_distance) continue;
          {
            const size_t prev_ix = (pos - backward) & ringbuffer_mask;
            if (BROTLI_PREDICT_FALSE(prev_ix + best_len > ringbuffer_mask) ||
                ringbuffer[cur_ix_masked + best_len] != ringbuffer[prev_ix + best_len]) {
              continue;
            }
            {
              const size_t len = FindMatchLengthWithLimit(
                  &ringbuffer[prev_ix], &ringbuffer[cur_ix_masked], max_len);
              if (len > best_len) {
                const size_t r = RelaxRingMatchQ10(
                    nodes, costs, i, start, best_len, len, backward, j, inscode,
                    base_cost, base_cost + cost_dist[j], max_zopfli_len,
                    cmd_cost_tbl[inscode], last_cmd_tbl[inscode], cost_cmd);
                result = BROTLI_MAX(size_t, result, r);
                best_len = len;
              }
            }
          }
        }
      }

      if (k >= 2) continue;

      /* Candidate matches: cache per-match distance cost across k = 0 and k = 1. */
      {
        size_t len = min_len;
        const float* BROTLI_RESTRICT row = cmd_cost_tbl[inscode];
        for (size_t j = 0; j < n_m; ++j) {
          BackwardMatch match = cur_matches[j];
          size_t dist = match.distance;
          BROTLI_BOOL is_dict = TO_BROTLI_BOOL(dist > dictionary_start);
          float dist_cost;
          size_t max_match_len;
          if (k == 0) {
            size_t dist_code = dist + BROTLI_NUM_DISTANCE_SHORT_CODES - 1;
            uint16_t dist_symbol;
            uint32_t distextra;
            PrefixEncodeCopyDistance(dist_code, ndirect, npostfix,
                                     &dist_symbol, &distextra);
            match_dcost[j] = (float)(dist_symbol >> 10) +
                cost_dist[dist_symbol & 0x3FF];
          }
          dist_cost = base_cost + match_dcost[j];
          max_match_len = BackwardMatchLength(&match);
          if (len < max_match_len &&
              (is_dict || max_match_len > max_zopfli_len)) {
            len = max_match_len;
          }
          if (is_dict || max_match_len > max_zopfli_len) {
            if (len <= max_match_len) {
              const size_t len_code =
                  is_dict ? BackwardMatchLengthCode(&match) : len;
              const uint16_t copycode = GetCopyLengthCode(len_code);
              const uint16_t cmdcode = CombineLengthCodes(inscode, copycode, 0);
              const float cost = dist_cost +
                  ((float)GetCopyExtra(copycode) + cost_cmd[cmdcode]);
              if (cost < costs[i + len]) {
                costs[i + len] = cost;
                UpdateZopfliNode(nodes, i, start, len, len_code, dist, 0, cost);
                result = BROTLI_MAX(size_t, result, len);
              }
              len++;
            }
          } else {
#if defined(__AVX2__)
            __m256 vdc = _mm256_set1_ps(dist_cost);
            /* The last step is narrower than 8 lengths: lanes past
               max_match_len are computed and masked off (both arrays are
               padded, see the table setup). */
            while (len <= max_match_len) {
              const size_t nl = BROTLI_MIN(size_t, 8, max_match_len - len + 1);
              __m256 vc = _mm256_add_ps(vdc, _mm256_loadu_ps(&row[len]));
              __m256 vcur = _mm256_loadu_ps(&costs[i + len]);
              unsigned mask = (unsigned)_mm256_movemask_ps(
                  _mm256_cmp_ps(vc, vcur, _CMP_LT_OQ)) & ((1u << nl) - 1u);
              if (mask != 0) {
                float tmpc[8];
                _mm256_storeu_ps(tmpc, vc);
                while (mask) {
                  unsigned b = (unsigned)AbrotliCtz32((uint32_t)mask);
                  size_t l = len + b;
                  mask &= mask - 1;
                  costs[i + l] = tmpc[b];
                  UpdateZopfliNode(nodes, i, start, l, l, dist, 0, tmpc[b]);
                  result = BROTLI_MAX(size_t, result, l);
                }
              }
              len += nl;
            }
#endif
            for (; len <= max_match_len; ++len) {
              const float cost = dist_cost + row[len];
              if (cost < costs[i + len]) {
                costs[i + len] = cost;
                UpdateZopfliNode(nodes, i, start, len, len, dist, 0, cost);
                result = BROTLI_MAX(size_t, result, len);
              }
            }
          }
        }
      }
    }

    {
      size_t skip = result;
      if (skip < BROTLI_LONG_COPY_QUICK_STEP) skip = 0;
      cur_match_pos += n_m;
      if (n_m == 1 &&
          BackwardMatchLength(&matches[cur_match_pos - 1]) > max_zopfli_len) {
        skip = BROTLI_MAX(size_t,
            BackwardMatchLength(&matches[cur_match_pos - 1]), skip);
      }
      if (skip > 1) {
        skip--;
        while (skip) {
          i++;
          if (i + 3 >= num_bytes) break;
          EvaluateNodeSoA(position + stream_offset, i, max_backward_limit,
                          dist_cache, model, costs, &queue, nodes);
          cur_match_pos += num_matches[i];
          skip--;
        }
      }
    }
  }
  return ComputeShortestPathFromNodes(num_bytes, nodes);
}

static size_t ZopfliIterate(size_t num_bytes, size_t position,
    const uint8_t* ringbuffer, size_t ringbuffer_mask,
    const BrotliEncoderParams* params, const size_t gap, const int* dist_cache,
    const ZopfliCostModel* model, const uint32_t* num_matches,
    const BackwardMatch* matches, ZopfliNode* nodes) {
  const size_t stream_offset = params->stream_offset;
  const size_t max_backward_limit = BROTLI_MAX_BACKWARD_LIMIT(params->lgwin);
  const size_t max_zopfli_len = MaxZopfliLen(params);
  StartPosQueue queue;
  size_t cur_match_pos = 0;
  size_t i;
  nodes[0].length = 0;
  nodes[0].u.cost = 0;
  InitStartPosQueue(&queue);
  for (i = 0; i + 3 < num_bytes; i++) {
    size_t skip = UpdateNodes(num_bytes, position, i, ringbuffer,
        ringbuffer_mask, params, max_backward_limit, dist_cache,
        num_matches[i], &matches[cur_match_pos], model, &queue, nodes);
    if (skip < BROTLI_LONG_COPY_QUICK_STEP) skip = 0;
    cur_match_pos += num_matches[i];
    if (num_matches[i] == 1 &&
        BackwardMatchLength(&matches[cur_match_pos - 1]) > max_zopfli_len) {
      skip = BROTLI_MAX(size_t,
          BackwardMatchLength(&matches[cur_match_pos - 1]), skip);
    }
    if (skip > 1) {
      skip--;
      while (skip) {
        i++;
        if (i + 3 >= num_bytes) break;
        EvaluateNode(position + stream_offset, i, max_backward_limit, gap,
            dist_cache, model, &queue, nodes);
        cur_match_pos += num_matches[i];
        skip--;
      }
    }
  }
  return ComputeShortestPathFromNodes(num_bytes, nodes);
}

static void MergeMatches(BackwardMatch* dst,
    BackwardMatch* src1, size_t len1, BackwardMatch* src2, size_t len2) {
  while (len1 > 0 && len2 > 0) {
    size_t l1 = BackwardMatchLength(src1);
    size_t l2 = BackwardMatchLength(src2);
    if (l1 < l2 || ((l1 == l2) && (src1->distance < src2->distance))) {
      *dst++ = *src1++;
      len1--;
    } else {
      *dst++ = *src2++;
      len2--;
    }
  }
  while (len1-- > 0) *dst++ = *src1++;
  while (len2-- > 0) *dst++ = *src2++;
}

static BROTLI_INLINE size_t ComputeMinCopyLenSoA(
    const float start_cost, const float* BROTLI_RESTRICT costs,
    const size_t num_bytes, const size_t pos) {
  float min_cost = start_cost;
  size_t len = 2;
  size_t next_len_bucket = 4;
  size_t next_len_offset = 10;
  /* Scalar scan through the first length bucket (len < 10). */
  while (len < 10 && pos + len <= num_bytes && costs[pos + len] <= min_cost) {
    ++len;
  }
  if (len < 10 || pos + len > num_bytes) return len;
  min_cost += 1.0f;
  next_len_offset = 14;
  next_len_bucket = 8;
  for (;;) {
    const size_t limit = BROTLI_MIN(size_t, next_len_offset, num_bytes - pos + 1);
#if defined(__AVX2__)
    __m256 vmc = _mm256_set1_ps(min_cost);
    while (len + 8 <= limit) {
      __m256 vc = _mm256_loadu_ps(&costs[pos + len]);
      int mask = _mm256_movemask_ps(_mm256_cmp_ps(vc, vmc, _CMP_LE_OQ));
      if (mask != 0xFF) {
        return len + (size_t)AbrotliCtz32((uint32_t)(~mask & 0xFF));
      }
      len += 8;
    }
#endif
    while (len < limit && costs[pos + len] <= min_cost) ++len;
    if (len < next_len_offset || pos + len > num_bytes) return len;
    min_cost += 1.0f;
    next_len_offset += next_len_bucket;
    next_len_bucket *= 2;
  }
}

static BROTLI_INLINE size_t RelaxRingMatchQ10(
    ZopfliNode* BROTLI_RESTRICT nodes, float* BROTLI_RESTRICT costs,
    size_t i, size_t start, size_t best_len, size_t len, size_t backward,
    size_t j, uint16_t inscode, float base_cost, float dist_cost,
    size_t max_zopfli_len,
    const float* BROTLI_RESTRICT cmd_row,
    const float* BROTLI_RESTRICT last_row,
    const float* BROTLI_RESTRICT cost_cmd) {
  size_t result = 0;
  size_t l = best_len + 1;
#if defined(__AVX2__)
  {
    /* Lengths inside the fused cost tables, 8 at a time. Same single float
       add per length as the scalar loop below. */
    const size_t tbl_end = BROTLI_MIN(size_t, len, max_zopfli_len);
    const float* BROTLI_RESTRICT row = (j == 0) ? last_row : cmd_row;
    const __m256 vadd = _mm256_set1_ps(j == 0 ? base_cost : dist_cost);
    while (l <= tbl_end) {
      const size_t nl = BROTLI_MIN(size_t, 8, tbl_end - l + 1);
      const __m256 vc = _mm256_add_ps(vadd, _mm256_loadu_ps(&row[l]));
      unsigned mask = (unsigned)_mm256_movemask_ps(
          _mm256_cmp_ps(vc, _mm256_loadu_ps(&costs[i + l]), _CMP_LT_OQ)) &
          ((1u << nl) - 1u);
      if (mask != 0) {
        float tmpc[8];
        _mm256_storeu_ps(tmpc, vc);
        while (mask) {
          const unsigned b = (unsigned)AbrotliCtz32((uint32_t)mask);
          const size_t ll = l + b;
          mask &= mask - 1;
          costs[i + ll] = tmpc[b];
          UpdateZopfliNode(nodes, i, start, ll, ll, backward, j + 1, tmpc[b]);
          result = BROTLI_MAX(size_t, result, ll);
        }
      }
      l += nl;
    }
  }
#endif
  for (; l <= len; ++l) {
    float cost;
    if (l <= max_zopfli_len) {
      cost = (j == 0 ? base_cost : dist_cost) +
             (j == 0 ? last_row[l] : cmd_row[l]);
    } else {
      const uint16_t copycode = GetCopyLengthCode(l);
      const uint16_t cmdcode = CombineLengthCodes(inscode, copycode, j == 0);
      cost = (cmdcode < 128 ? base_cost : dist_cost) +
             ((float)GetCopyExtra(copycode) + cost_cmd[cmdcode]);
    }
    if (cost < costs[i + l]) {
      costs[i + l] = cost;
      UpdateZopfliNode(nodes, i, start, l, l, backward, j + 1, cost);
      result = BROTLI_MAX(size_t, result, l);
    }
  }
  return result;
}

static size_t BrotliZopfliComputeShortestPathFastQ10(
    MemoryManager* m, size_t num_bytes, size_t position,
    const uint8_t* ringbuffer, size_t ringbuffer_mask,
    ContextLut literal_context_lut,
    const BrotliEncoderParams* params, const int* dist_cache, Hasher* hasher,
    ZopfliNode* nodes) {
  const size_t stream_offset = params->stream_offset;
  const size_t max_backward_limit = BROTLI_MAX_BACKWARD_LIMIT(params->lgwin);
  const size_t max_zopfli_len = MAX_ZOPFLI_LEN_QUALITY_10;
  const BROTLI_BOOL use_h12 =
      TO_BROTLI_BOOL(hasher->common.params.type == 12);
  const size_t hash_len = use_h12 ? HashTypeLengthH12() : HashTypeLengthH10();
  const size_t lookahead = use_h12 ? StoreLookaheadH12() : StoreLookaheadH10();
  BackwardMatch* BROTLI_RESTRICT matches =
      BROTLI_ALLOC(m, BackwardMatch, MAX_NUM_MATCHES_H10 + 64);
  const size_t store_end = num_bytes >= lookahead ?
      position + num_bytes - lookahead + 1 : position;
  ZopfliCostModel* model = BROTLI_ALLOC(m, ZopfliCostModel, 1);
  float* BROTLI_RESTRICT costs = BROTLI_ALLOC(
      m, float,
      num_bytes + 32 + 2u * 24u * (MAX_ZOPFLI_LEN_QUALITY_10 + 16));
  size_t idx;
  if (BROTLI_IS_OOM(m) || BROTLI_IS_NULL(model) || BROTLI_IS_NULL(matches) ||
      BROTLI_IS_NULL(costs)) {
    return 0;
  }
  for (idx = 0; idx < num_bytes + 32; ++idx) costs[idx] = kInfinity;
  costs[0] = 0.0f;
  nodes[0].length = 0;
  nodes[0].u.cost = 0;
  InitZopfliCostModel(m, model, &params->dist, num_bytes);
  if (BROTLI_IS_OOM(m)) return 0;
  ZopfliCostModelCalibrateFastQ10(
      m, model, position, ringbuffer, ringbuffer_mask, literal_context_lut,
      params, dist_cache);

  /* Fused copy_extra + cost_cmd tables (and fused last-dist cost when cmd1 >= 128). */
  float (*cmd_cost_tbl)[MAX_ZOPFLI_LEN_QUALITY_10 + 16] =
      (float (*)[MAX_ZOPFLI_LEN_QUALITY_10 + 16])(costs + num_bytes + 32);
  float (*last_cmd_tbl)[MAX_ZOPFLI_LEN_QUALITY_10 + 16] = cmd_cost_tbl + 24;
  {
    uint16_t ic;
    size_t l;
    for (ic = 0; ic < 24; ++ic) {
      cmd_cost_tbl[ic][0] = cmd_cost_tbl[ic][1] = 0.0f;
      last_cmd_tbl[ic][0] = last_cmd_tbl[ic][1] = 0.0f;
      for (l = max_zopfli_len + 1; l < max_zopfli_len + 16; ++l) {
        cmd_cost_tbl[ic][l] = 0.0f;
        last_cmd_tbl[ic][l] = 0.0f;
      }
      for (l = 2; l <= max_zopfli_len; ++l) {
        uint16_t cc = GetCopyLengthCode(l);
        float cext = (float)GetCopyExtra(cc);
        uint16_t cmd0 = CombineLengthCodes(ic, cc, 0);
        uint16_t cmd1 = CombineLengthCodes(ic, cc, 1);
        cmd_cost_tbl[ic][l] = cext + model->cost_cmd_[cmd0];
        last_cmd_tbl[ic][l] =
            cext + model->cost_cmd_[cmd1] +
            (cmd1 < 128 ? 0.0f : model->cost_dist_[0]);
      }
    }
  }

  const float* BROTLI_RESTRICT lit_costs = model->literal_costs_;
  const float min_cost_cmd = model->min_cost_cmd_;
  const float* BROTLI_RESTRICT cost_dist = model->cost_dist_;
  const float* BROTLI_RESTRICT cost_cmd = model->cost_cmd_;
  const uint32_t ndirect = params->dist.num_direct_distance_codes;
  const uint32_t npostfix = params->dist.distance_postfix_bits;

  /* q10 has MaxZopfliCandidates == 1, so only the single best starting
     position is needed (keeping newer on exact ties like StartPosQueuePush). */
  PosData best_pos;
  best_pos.costdiff = kInfinity;
  best_pos.pos = 0;
  best_pos.cost = kInfinity;
  best_pos.distance_cache[0] = dist_cache[0];
  best_pos.distance_cache[1] = dist_cache[1];
  best_pos.distance_cache[2] = dist_cache[2];
  best_pos.distance_cache[3] = dist_cache[3];

  #define EVAL_NODE_Q10(p_idx) do { \
    float nc_ = costs[p_idx]; \
    nodes[p_idx].u.shortcut = ComputeDistanceShortcut( \
        position + stream_offset, (p_idx), max_backward_limit, 0, nodes); \
    if (nc_ <= lit_costs[p_idx]) { \
      float cd_ = nc_ - lit_costs[p_idx]; \
      if (cd_ <= best_pos.costdiff) { \
        best_pos.pos = (p_idx); \
        best_pos.cost = nc_; \
        best_pos.costdiff = cd_; \
        ComputeDistanceCache((p_idx), dist_cache, nodes, \
                             best_pos.distance_cache); \
      } \
    } \
  } while (0)

  /* Seeded search (BROTLI_PARAM_Q10_SEEDED_SEARCH, H12 only): the longest
     match of at least kSeedMinMatch bytes seen so far covers the positions up
     to seed_end, where its tail at distance seed_dist is a known match. */
  const BROTLI_BOOL seeded =
      TO_BROTLI_BOOL(use_h12 && params->q10_seeded_search);
  static const size_t kSeedMinMatch = 16;
  static const size_t kSeedMinTail = 6;
  size_t seed_end = 0;
  size_t seed_dist = 0;

  for (size_t i = 0; i + hash_len - 1 < num_bytes; ++i) {
    const size_t pos = position + i;
    const size_t cur_ix_masked = pos & ringbuffer_mask;
    const size_t max_distance = BROTLI_MIN(size_t, pos, max_backward_limit);
    const size_t dictionary_start =
        BROTLI_MIN(size_t, pos + stream_offset, max_backward_limit);
    const size_t max_len = num_bytes - i;
    size_t num_matches;
    if (use_h12) {
      const size_t seed_len =
          (seeded && i + kSeedMinTail <= seed_end && seed_end - i < max_len &&
           seed_dist <= max_distance) ? seed_end - i : 0;
      num_matches = FindAllMatchesSeededH12(&hasher->privat._H12,
          params->dictionary.contextual.dict[0], ringbuffer, ringbuffer_mask,
          pos, max_len, max_distance, dictionary_start, params,
          seed_len, seed_dist, matches);
      if (seeded && num_matches > 0) {
        const BackwardMatch* last = &matches[num_matches - 1];
        const size_t last_len = BackwardMatchLength(last);
        /* Distances above max_distance are static dictionary references. */
        if (last_len >= kSeedMinMatch && last->distance <= max_distance &&
            i + last_len > seed_end) {
          seed_end = i + last_len;
          seed_dist = last->distance;
        }
      }
    } else {
      num_matches = FindAllMatchesH10(&hasher->privat._H10,
          params->dictionary.contextual.dict[0], ringbuffer, ringbuffer_mask,
          pos, max_len, max_distance, dictionary_start, params, matches);
    }
    if (num_matches > 0 &&
        BackwardMatchLength(&matches[num_matches - 1]) > max_zopfli_len) {
      matches[0] = matches[num_matches - 1];
      num_matches = 1;
    }

    EVAL_NODE_Q10(i);
    {
      const float lc_i = lit_costs[i];
      const size_t start = best_pos.pos;
      const uint16_t inscode = GetInsertLengthCode(i - start);
      const float base_cost =
          best_pos.costdiff + (float)GetInsertExtra(inscode) + lc_i;
      const float min_cost =
          (best_pos.cost + min_cost_cmd) + (lc_i - lit_costs[start]);
      const size_t min_len =
          ComputeMinCopyLenSoA(min_cost, costs, num_bytes, i);
      size_t result = 0;
      size_t best_len = min_len - 1;
      const int d0 = best_pos.distance_cache[0];
      const int d1 = best_pos.distance_cache[1];
      const int d2 = best_pos.distance_cache[2];
      const int d3 = best_pos.distance_cache[3];
      const int dc16[16] = {
        d0, d1, d2, d3,
        d0 - 1, d0 + 1, d0 - 2, d0 + 2, d0 - 3, d0 + 3,
        d1 - 1, d1 + 1, d1 - 2, d1 + 2, d1 - 3, d1 + 3
      };

      /* 16 distance-ring probes (non-wrapping fast check). */
      if (BROTLI_PREDICT_TRUE(pos <= ringbuffer_mask && best_len < max_len)) {
        const size_t init_best = best_len;
        const uint8_t* cont_ptr = ringbuffer + pos + init_best;
        const uint8_t cont = ringbuffer[cur_ix_masked + init_best];
        const size_t lim = BROTLI_MIN(size_t, max_distance, pos);
        uint32_t hit_mask = 0;
#if defined(__AVX2__)
        /* Compute validity (1 <= dc16[j] <= lim) in 8-wide SIMD and clamp
           invalid offsets to 0 so continuation byte loads never out-of-bounds. */
        {
          const __m256i vmax_u = _mm256_set1_epi32((int)(uint32_t)lim ^ (int)0x80000000u);
          const __m256i vsign = _mm256_set1_epi32((int)0x80000000u);
          const __m256i vone = _mm256_set1_epi32(1);
          __m256i vd0 = _mm256_loadu_si256((const __m256i*)(const void*)&dc16[0]);
          __m256i vd1 = _mm256_loadu_si256((const __m256i*)(const void*)&dc16[8]);
          __m256i vm0 = _mm256_cmpgt_epi32(
              vmax_u, _mm256_xor_si256(_mm256_sub_epi32(vd0, vone), vsign));
          __m256i vm1 = _mm256_cmpgt_epi32(
              vmax_u, _mm256_xor_si256(_mm256_sub_epi32(vd1, vone), vsign));
          vd0 = _mm256_and_si256(vd0, vm0);
          vd1 = _mm256_and_si256(vd1, vm1);
          /* Note: cmpgt(vmax_u, (bw-1)^sign) is true iff (bw-1) < lim. */
          int safe_d[16];
          _mm256_storeu_si256((__m256i*)(void*)&safe_d[0], vd0);
          _mm256_storeu_si256((__m256i*)(void*)&safe_d[8], vd1);
          uint32_t m0 = (uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(vm0));
          uint32_t m1 = (uint32_t)_mm256_movemask_ps(_mm256_castsi256_ps(vm1));
          uint32_t valid_mask = m0 | (m1 << 8);
          /* Gather 16 continuation bytes and compare in one SSE2 vector. */
          __m128i vc = _mm_setr_epi8(
              (char)cont_ptr[-safe_d[0]], (char)cont_ptr[-safe_d[1]],
              (char)cont_ptr[-safe_d[2]], (char)cont_ptr[-safe_d[3]],
              (char)cont_ptr[-safe_d[4]], (char)cont_ptr[-safe_d[5]],
              (char)cont_ptr[-safe_d[6]], (char)cont_ptr[-safe_d[7]],
              (char)cont_ptr[-safe_d[8]], (char)cont_ptr[-safe_d[9]],
              (char)cont_ptr[-safe_d[10]], (char)cont_ptr[-safe_d[11]],
              (char)cont_ptr[-safe_d[12]], (char)cont_ptr[-safe_d[13]],
              (char)cont_ptr[-safe_d[14]], (char)cont_ptr[-safe_d[15]]);
          hit_mask = (uint32_t)_mm_movemask_epi8(
              _mm_cmpeq_epi8(vc, _mm_set1_epi8((char)cont))) & valid_mask;
        }
#else
        for (size_t j = 0; j < BROTLI_NUM_DISTANCE_SHORT_CODES; ++j) {
          const size_t backward = (size_t)dc16[j];
          if (backward - 1 < lim && cont_ptr[-(ptrdiff_t)backward] == cont) {
            hit_mask |= (1u << j);
          }
        }
#endif
        while (hit_mask && best_len < max_len) {
          const size_t j = (size_t)AbrotliCtz32((uint32_t)hit_mask);
          const size_t backward = (size_t)dc16[j];
          const size_t prev_ix = pos - backward;
          hit_mask &= hit_mask - 1;
          if (best_len != init_best &&
              ringbuffer[cur_ix_masked + best_len] != ringbuffer[prev_ix + best_len]) {
            continue;
          }
          {
            const size_t len = FindMatchLengthWithLimit(
                &ringbuffer[prev_ix], &ringbuffer[cur_ix_masked], max_len);
            if (len > best_len) {
              const size_t r = RelaxRingMatchQ10(
                  nodes, costs, i, start, best_len, len, backward, j, inscode,
                  base_cost, base_cost + cost_dist[j], max_zopfli_len,
                  cmd_cost_tbl[inscode], last_cmd_tbl[inscode],
                  cost_cmd);
              result = BROTLI_MAX(size_t, result, r);
              best_len = len;
            }
          }
        }
      } else {
        for (size_t j = 0; j < BROTLI_NUM_DISTANCE_SHORT_CODES && best_len < max_len; ++j) {
          const size_t backward = (size_t)dc16[j];
          if (backward - 1 >= max_distance) continue;
          {
            const size_t prev_ix = (pos - backward) & ringbuffer_mask;
            if (BROTLI_PREDICT_FALSE(prev_ix + best_len > ringbuffer_mask) ||
                ringbuffer[cur_ix_masked + best_len] != ringbuffer[prev_ix + best_len]) {
              continue;
            }
            {
              const size_t len = FindMatchLengthWithLimit(
                  &ringbuffer[prev_ix], &ringbuffer[cur_ix_masked], max_len);
              if (len > best_len) {
                const size_t r = RelaxRingMatchQ10(
                    nodes, costs, i, start, best_len, len, backward, j, inscode,
                    base_cost, base_cost + cost_dist[j], max_zopfli_len,
                    cmd_cost_tbl[inscode], last_cmd_tbl[inscode],
                    cost_cmd);
                result = BROTLI_MAX(size_t, result, r);
                best_len = len;
              }
            }
          }
        }
      }

      /* Candidate matches (AVX2 8-wide filter when inside table range). */
      {
        size_t len = min_len;
        const float* BROTLI_RESTRICT row = cmd_cost_tbl[inscode];
        for (size_t j = 0; j < num_matches; ++j) {
          BackwardMatch match = matches[j];
          size_t dist = match.distance;
          BROTLI_BOOL is_dict = TO_BROTLI_BOOL(dist > dictionary_start);
          size_t dist_code = dist + BROTLI_NUM_DISTANCE_SHORT_CODES - 1;
          uint16_t dist_symbol;
          uint32_t distextra;
          float dist_cost;
          size_t max_match_len;
          PrefixEncodeCopyDistance(dist_code, ndirect, npostfix,
                                   &dist_symbol, &distextra);
          dist_cost = base_cost + (float)(dist_symbol >> 10) +
              cost_dist[dist_symbol & 0x3FF];
          max_match_len = BackwardMatchLength(&match);
          if (len < max_match_len &&
              (is_dict || max_match_len > max_zopfli_len)) {
            len = max_match_len;
          }
          if (is_dict || max_match_len > max_zopfli_len) {
            if (len <= max_match_len) {
              const size_t len_code =
                  is_dict ? BackwardMatchLengthCode(&match) : len;
              const uint16_t copycode = GetCopyLengthCode(len_code);
              const uint16_t cmdcode = CombineLengthCodes(inscode, copycode, 0);
              const float cost =
                  (dist_cost + (float)GetCopyExtra(copycode)) + cost_cmd[cmdcode];
              if (cost < costs[i + len]) {
                costs[i + len] = cost;
                UpdateZopfliNode(nodes, i, start, len, len_code, dist, 0, cost);
                result = BROTLI_MAX(size_t, result, len);
              }
              len++;
            }
          } else {
#if defined(__AVX2__)
            __m256 vdc = _mm256_set1_ps(dist_cost);
            /* The last step is narrower than 8 lengths: lanes past
               max_match_len are computed and masked off (both arrays are
               padded, see the table setup). */
            while (len <= max_match_len) {
              const size_t nl = BROTLI_MIN(size_t, 8, max_match_len - len + 1);
              __m256 vc = _mm256_add_ps(vdc, _mm256_loadu_ps(&row[len]));
              __m256 vcur = _mm256_loadu_ps(&costs[i + len]);
              unsigned mask = (unsigned)_mm256_movemask_ps(
                  _mm256_cmp_ps(vc, vcur, _CMP_LT_OQ)) & ((1u << nl) - 1u);
              if (mask != 0) {
                float tmpc[8];
                _mm256_storeu_ps(tmpc, vc);
                while (mask) {
                  unsigned b = (unsigned)AbrotliCtz32((uint32_t)mask);
                  size_t l = len + b;
                  mask &= mask - 1;
                  costs[i + l] = tmpc[b];
                  UpdateZopfliNode(nodes, i, start, l, l, dist, 0, tmpc[b]);
                  result = BROTLI_MAX(size_t, result, l);
                }
              }
              len += nl;
            }
#endif
            for (; len <= max_match_len; ++len) {
              const float cost = dist_cost + row[len];
              if (cost < costs[i + len]) {
                costs[i + len] = cost;
                UpdateZopfliNode(nodes, i, start, len, len, dist, 0, cost);
                result = BROTLI_MAX(size_t, result, len);
              }
            }
          }
        }
      }

      {
        size_t skip = result;
        if (skip < BROTLI_LONG_COPY_QUICK_STEP) skip = 0;
        if (num_matches == 1 &&
            BackwardMatchLength(&matches[0]) > max_zopfli_len) {
          skip = BROTLI_MAX(size_t, BackwardMatchLength(&matches[0]), skip);
        }
        if (skip > 1) {
          if (use_h12) {
            StoreRangeH12(&hasher->privat._H12, ringbuffer, ringbuffer_mask,
                pos + 1, BROTLI_MIN(size_t, pos + skip, store_end));
          } else {
            StoreRangeH10(&hasher->privat._H10, ringbuffer, ringbuffer_mask,
                pos + 1, BROTLI_MIN(size_t, pos + skip, store_end));
          }
          skip--;
          while (skip) {
            i++;
            if (i + hash_len - 1 >= num_bytes) break;
            EVAL_NODE_Q10(i);
            skip--;
          }
        }
      }
    }
  }
  #undef EVAL_NODE_Q10
  BROTLI_FREE(m, costs);
  CleanupZopfliCostModel(m, model);
  BROTLI_FREE(m, model);
  BROTLI_FREE(m, matches);
  return ComputeShortestPathFromNodes(num_bytes, nodes);
}

/* REQUIRES: nodes != NULL and len(nodes) >= num_bytes + 1 */
size_t BrotliZopfliComputeShortestPath(MemoryManager* m, size_t num_bytes,
    size_t position, const uint8_t* ringbuffer, size_t ringbuffer_mask,
    ContextLut literal_context_lut, const BrotliEncoderParams* params,
    const int* dist_cache, Hasher* hasher, ZopfliNode* nodes) {
  if (params->quality <= 10 && params->dictionary.compound.total_size == 0 &&
      !params->dictionary.contextual.context_based &&
      ((position & ringbuffer_mask) + num_bytes <= ringbuffer_mask)) {
    return BrotliZopfliComputeShortestPathFastQ10(
        m, num_bytes, position, ringbuffer, ringbuffer_mask,
        literal_context_lut, params, dist_cache, hasher, nodes);
  }
  const size_t stream_offset = params->stream_offset;
  const size_t max_backward_limit = BROTLI_MAX_BACKWARD_LIMIT(params->lgwin);
  const size_t max_zopfli_len = MaxZopfliLen(params);
  StartPosQueue queue;
  const BROTLI_BOOL use_h12 =
      TO_BROTLI_BOOL(hasher->common.params.type == 12);
  const size_t hash_len = use_h12 ? HashTypeLengthH12() : HashTypeLengthH10();
  const size_t lookahead = use_h12 ? StoreLookaheadH12() : StoreLookaheadH10();
  BackwardMatch* BROTLI_RESTRICT matches =
      BROTLI_ALLOC(m, BackwardMatch, 2 * (MAX_NUM_MATCHES_H10 + 64));
  const size_t store_end = num_bytes >= lookahead ?
      position + num_bytes - lookahead + 1 : position;
  size_t i;
  const CompoundDictionary* addon = &params->dictionary.compound;
  size_t gap = addon->total_size;
  size_t lz_matches_offset =
      (addon->num_chunks != 0) ? (MAX_NUM_MATCHES_H10 + 128) : 0;
  ZopfliCostModel* model = BROTLI_ALLOC(m, ZopfliCostModel, 1);
  if (BROTLI_IS_OOM(m) || BROTLI_IS_NULL(model) || BROTLI_IS_NULL(matches)) {
    return 0;
  }
  nodes[0].length = 0;
  nodes[0].u.cost = 0;
  InitZopfliCostModel(m, model, &params->dist, num_bytes);
  if (BROTLI_IS_OOM(m)) return 0;
  ZopfliCostModelSetFromLiteralCosts(
      model, position, ringbuffer, ringbuffer_mask);
  InitStartPosQueue(&queue);
  for (i = 0; i + hash_len - 1 < num_bytes; i++) {
    const size_t pos = position + i;
    const size_t max_distance = BROTLI_MIN(size_t, pos, max_backward_limit);
    const size_t dictionary_start = BROTLI_MIN(size_t,
        pos + stream_offset, max_backward_limit);
    size_t skip;
    size_t num_matches;
    int dict_id = 0;
    if (params->dictionary.contextual.context_based) {
      uint8_t p1 = pos >= 1 ?
          ringbuffer[(size_t)(pos - 1) & ringbuffer_mask] : 0;
      uint8_t p2 = pos >= 2 ?
          ringbuffer[(size_t)(pos - 2) & ringbuffer_mask] : 0;
      dict_id = params->dictionary.contextual.context_map[
          BROTLI_CONTEXT(p1, p2, literal_context_lut)];
    }
    num_matches = use_h12 ?
        FindAllMatchesH12(&hasher->privat._H12,
            params->dictionary.contextual.dict[dict_id],
            ringbuffer, ringbuffer_mask, pos, num_bytes - i, max_distance,
            dictionary_start + gap, params, &matches[lz_matches_offset]) :
        FindAllMatchesH10(&hasher->privat._H10,
            params->dictionary.contextual.dict[dict_id],
            ringbuffer, ringbuffer_mask, pos, num_bytes - i, max_distance,
            dictionary_start + gap, params, &matches[lz_matches_offset]);
    if (addon->num_chunks != 0) {
      size_t cd_matches = LookupAllCompoundDictionaryMatches(addon,
          ringbuffer, ringbuffer_mask, pos, 3, num_bytes - i,
          dictionary_start, params->dist.max_distance,
          &matches[lz_matches_offset - 64], 64);
      MergeMatches(matches, &matches[lz_matches_offset - 64], cd_matches,
          &matches[lz_matches_offset], num_matches);
      num_matches += cd_matches;
    }
    if (num_matches > 0 &&
        BackwardMatchLength(&matches[num_matches - 1]) > max_zopfli_len) {
      matches[0] = matches[num_matches - 1];
      num_matches = 1;
    }
    skip = UpdateNodes(num_bytes, position, i, ringbuffer, ringbuffer_mask,
        params, max_backward_limit, dist_cache, num_matches, matches, model,
        &queue, nodes);
    if (skip < BROTLI_LONG_COPY_QUICK_STEP) skip = 0;
    if (num_matches == 1 && BackwardMatchLength(&matches[0]) > max_zopfli_len) {
      skip = BROTLI_MAX(size_t, BackwardMatchLength(&matches[0]), skip);
    }
    if (skip > 1) {
      /* Add the tail of the copy to the hasher. */
      if (use_h12) {
        StoreRangeH12(&hasher->privat._H12,
            ringbuffer, ringbuffer_mask, pos + 1, BROTLI_MIN(
            size_t, pos + skip, store_end));
      } else {
        StoreRangeH10(&hasher->privat._H10,
            ringbuffer, ringbuffer_mask, pos + 1, BROTLI_MIN(
            size_t, pos + skip, store_end));
      }
      skip--;
      while (skip) {
        i++;
        if (i + hash_len - 1 >= num_bytes) break;
        EvaluateNode(position + stream_offset, i, max_backward_limit, gap,
            dist_cache, model, &queue, nodes);
        skip--;
      }
    }
  }
  CleanupZopfliCostModel(m, model);
  BROTLI_FREE(m, model);
  BROTLI_FREE(m, matches);
  return ComputeShortestPathFromNodes(num_bytes, nodes);
}

void BrotliCreateZopfliBackwardReferences(MemoryManager* m, size_t num_bytes,
    size_t position, const uint8_t* ringbuffer, size_t ringbuffer_mask,
    ContextLut literal_context_lut, const BrotliEncoderParams* params,
    Hasher* hasher, int* dist_cache, size_t* last_insert_len,
    Command* commands, size_t* num_commands, size_t* num_literals) {
  ZopfliNode* nodes = BROTLI_ALLOC(m, ZopfliNode, num_bytes + 1);
  if (BROTLI_IS_OOM(m) || BROTLI_IS_NULL(nodes)) return;
  BrotliInitZopfliNodes(nodes, num_bytes + 1);
  *num_commands += BrotliZopfliComputeShortestPath(m, num_bytes,
      position, ringbuffer, ringbuffer_mask, literal_context_lut, params,
      dist_cache, hasher, nodes);
  if (BROTLI_IS_OOM(m)) return;
  BrotliZopfliCreateCommands(num_bytes, position, nodes, dist_cache,
      last_insert_len, params, commands, num_literals);
  BROTLI_FREE(m, nodes);
}

void BrotliCreateHqZopfliBackwardReferences(MemoryManager* m, size_t num_bytes,
    size_t position, const uint8_t* ringbuffer, size_t ringbuffer_mask,
    ContextLut literal_context_lut, const BrotliEncoderParams* params,
    Hasher* hasher, int* dist_cache, size_t* last_insert_len,
    Command* commands, size_t* num_commands, size_t* num_literals) {
  const size_t stream_offset = params->stream_offset;
  const size_t max_backward_limit = BROTLI_MAX_BACKWARD_LIMIT(params->lgwin);
  uint32_t* num_matches = BROTLI_ALLOC(m, uint32_t, num_bytes);
  size_t matches_size = 4 * num_bytes;
  const size_t store_end = num_bytes >= StoreLookaheadH10() ?
      position + num_bytes - StoreLookaheadH10() + 1 : position;
  size_t cur_match_pos = 0;
  size_t i;
  size_t orig_num_literals;
  size_t orig_last_insert_len;
  int orig_dist_cache[4];
  size_t orig_num_commands;
  ZopfliCostModel* model = BROTLI_ALLOC(m, ZopfliCostModel, 1);
  ZopfliNode* nodes;
  BackwardMatch* matches = BROTLI_ALLOC(m, BackwardMatch, matches_size);
  const CompoundDictionary* addon = &params->dictionary.compound;
  size_t gap = addon->total_size;
  size_t shadow_matches =
      (addon->num_chunks != 0) ? (MAX_NUM_MATCHES_H10 + 128) : 0;
  if (BROTLI_IS_OOM(m) || BROTLI_IS_NULL(model) ||
      BROTLI_IS_NULL(num_matches) || BROTLI_IS_NULL(matches)) {
    return;
  }
  for (i = 0; i + HashTypeLengthH10() - 1 < num_bytes; ++i) {
    const size_t pos = position + i;
    size_t max_distance = BROTLI_MIN(size_t, pos, max_backward_limit);
    size_t dictionary_start = BROTLI_MIN(size_t,
        pos + stream_offset, max_backward_limit);
    size_t max_length = num_bytes - i;
    size_t num_found_matches;
    size_t cur_match_end;
    size_t j;
    int dict_id = 0;
    if (params->dictionary.contextual.context_based) {
      uint8_t p1 = pos >= 1 ?
          ringbuffer[(size_t)(pos - 1) & ringbuffer_mask] : 0;
      uint8_t p2 = pos >= 2 ?
          ringbuffer[(size_t)(pos - 2) & ringbuffer_mask] : 0;
      dict_id = params->dictionary.contextual.context_map[
          BROTLI_CONTEXT(p1, p2, literal_context_lut)];
    }
    /* Ensure that we have enough free slots. */
    BROTLI_ENSURE_CAPACITY(m, BackwardMatch, matches, matches_size,
        cur_match_pos + MAX_NUM_MATCHES_H10 + shadow_matches);
    if (BROTLI_IS_OOM(m)) return;
    num_found_matches = FindAllMatchesH10(&hasher->privat._H10,
        params->dictionary.contextual.dict[dict_id],
        ringbuffer, ringbuffer_mask, pos, max_length,
        max_distance, dictionary_start + gap, params,
        &matches[cur_match_pos + shadow_matches]);
    if (addon->num_chunks != 0) {
      size_t cd_matches = LookupAllCompoundDictionaryMatches(addon,
          ringbuffer, ringbuffer_mask, pos, 3, max_length,
          dictionary_start, params->dist.max_distance,
          &matches[cur_match_pos + shadow_matches - 64], 64);
      MergeMatches(&matches[cur_match_pos],
          &matches[cur_match_pos + shadow_matches - 64], cd_matches,
          &matches[cur_match_pos + shadow_matches], num_found_matches);
      num_found_matches += cd_matches;
    }
    cur_match_end = cur_match_pos + num_found_matches;
    for (j = cur_match_pos; j + 1 < cur_match_end; ++j) {
      BROTLI_DCHECK(BackwardMatchLength(&matches[j]) <=
          BackwardMatchLength(&matches[j + 1]));
    }
    num_matches[i] = (uint32_t)num_found_matches;
    if (num_found_matches > 0) {
      const size_t match_len = BackwardMatchLength(&matches[cur_match_end - 1]);
      if (match_len > MAX_ZOPFLI_LEN_QUALITY_11) {
        const size_t skip = match_len - 1;
        matches[cur_match_pos++] = matches[cur_match_end - 1];
        num_matches[i] = 1;
        /* Add the tail of the copy to the hasher. */
        StoreRangeH10(&hasher->privat._H10,
                      ringbuffer, ringbuffer_mask, pos + 1,
                      BROTLI_MIN(size_t, pos + match_len, store_end));
        memset(&num_matches[i + 1], 0, skip * sizeof(num_matches[0]));
        i += skip;
      } else {
        cur_match_pos = cur_match_end;
      }
    }
  }
  orig_num_literals = *num_literals;
  orig_last_insert_len = *last_insert_len;
  memcpy(orig_dist_cache, dist_cache, 4 * sizeof(dist_cache[0]));
  orig_num_commands = *num_commands;
  nodes = BROTLI_ALLOC(m, ZopfliNode, num_bytes + 1);
  if (BROTLI_IS_OOM(m) || BROTLI_IS_NULL(nodes)) return;
  InitZopfliCostModel(m, model, &params->dist, num_bytes);
  if (BROTLI_IS_OOM(m)) return;
  {
    const BROTLI_BOOL use_fast_q11 = TO_BROTLI_BOOL(
        gap == 0 &&
        ((position & ringbuffer_mask) + num_bytes <= ringbuffer_mask));
    const size_t q11_extra_floats =
        2u * 24u * (MAX_ZOPFLI_LEN_QUALITY_11 + 16) +
        (MAX_NUM_MATCHES_H10 + 64u);
    float* costs = use_fast_q11
        ? BROTLI_ALLOC(m, float, num_bytes + 32 + q11_extra_floats)
        : NULL;
    if (BROTLI_IS_OOM(m)) return;
    for (i = 0; i < 2; i++) {
      BrotliInitZopfliNodes(nodes, num_bytes + 1);
      if (i == 0) {
        ZopfliCostModelSetFromLiteralCosts(
            model, position, ringbuffer, ringbuffer_mask);
      } else {
        ZopfliCostModelSetFromCommands(model, position, ringbuffer,
            ringbuffer_mask, commands, *num_commands - orig_num_commands,
            orig_last_insert_len);
      }
      *num_commands = orig_num_commands;
      *num_literals = orig_num_literals;
      *last_insert_len = orig_last_insert_len;
      memcpy(dist_cache, orig_dist_cache, 4 * sizeof(dist_cache[0]));
      if (use_fast_q11) {
        *num_commands += ZopfliIterateFastQ11(num_bytes, position, ringbuffer,
            ringbuffer_mask, params, dist_cache, model, num_matches, matches,
            costs, nodes);
      } else {
        *num_commands += ZopfliIterate(num_bytes, position, ringbuffer,
            ringbuffer_mask, params, gap, dist_cache, model, num_matches,
            matches, nodes);
      }
      BrotliZopfliCreateCommands(num_bytes, position, nodes, dist_cache,
          last_insert_len, params, commands, num_literals);
    }
    if (costs != NULL) BROTLI_FREE(m, costs);
  }
  CleanupZopfliCostModel(m, model);
  BROTLI_FREE(m, model);
  BROTLI_FREE(m, nodes);
  BROTLI_FREE(m, matches);
  BROTLI_FREE(m, num_matches);
}

#if defined(__cplusplus) || defined(c_plusplus)
}  /* extern "C" */
#endif
