/* Copyright 2026 abrotli authors. Distributed under MIT license.

   Node-API (v8) bindings for abrotli. Pure C, no node-addon-api.

   Native surface (wrapped by node/lib/index.js, which validates arguments):
     compressSync(input, params, maxOutputLength)           -> Buffer
     decompressSync(input, params, maxOutputLength)         -> Buffer
     compress(input, params, maxOutputLength, cb)           -> cb(err, Buffer)
     decompress(input, params, maxOutputLength, cb)         -> cb(err, Buffer)
     new Encoder(params)  .process(input, op, cb) -> cb(err, Buffer)
                          .close()
     new Decoder(params)  .process(input, cb)     -> cb(err, Buffer, finished)
                          .close()
     constants, version, isa
   input:  Buffer / TypedArray / DataView / ArrayBuffer (strings are converted
           in JS). Inputs are read in place, never copied (except resizable /
           growable ArrayBuffers, which JS copies); async calls hold a JS
           reference and pin the V8 BackingStore via pin.node until work
           completes. Do not detach, transfer or resize the input until an
           async call completes: the memory stays valid, but the result is
           undefined.
   params: null or a Uint32Array of [key, value, key, value, ...].
   Outputs are malloc'ed and handed to V8 as external buffers. */

#include <node_api.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <brotli/decode.h>
#include <brotli/encode.h>

#ifndef ABROTLI_NODE_ISA
#define ABROTLI_NODE_ISA "unknown"
#endif

/* How results reach JS. A result at most this large is copied into a
   V8-owned buffer and the native buffer is freed at once; larger ones are
   handed over as external buffers (no copy, freed by the GC).
   Sync calls copy up to 32 MiB: the scratch buffer is freed immediately, so
   malloc reuses warm memory on the next call, while an external buffer lives
   until a GC and every call faults in fresh pages (measured: ~1000 page faults
   per 4 MiB decode, about 12% slower than copying). 32 MiB is glibc's largest
   dynamic mmap threshold; above it both buffers would be fresh mmaps.
   Async calls and streams copy only tiny results, so the event loop never
   does a large memcpy; the page faults happen on the worker thread. */
#define ABROTLI_SYNC_COPY_MAX ((size_t)32 << 20)
#define ABROTLI_ASYNC_COPY_MAX ((size_t)1024)

#define CHECK_NAPI(env, call)                                        \
  do {                                                               \
    if ((call) != napi_ok) {                                         \
      ThrowLastError(env, #call);                                    \
      return NULL;                                                   \
    }                                                                \
  } while (0)

static void ThrowLastError(napi_env env, const char* what) {
  const napi_extended_error_info* info = NULL;
  bool pending = false;
  napi_is_exception_pending(env, &pending);
  if (pending) return;
  napi_get_last_error_info(env, &info);
  napi_throw_error(env, "ERR_ABROTLI_NAPI",
                   (info && info->error_message) ? info->error_message : what);
}

/* ------------------------------------------------------------------------ */
/* Growable output buffer.                                                    */

typedef struct {
  uint8_t* data;
  size_t len;
  size_t cap;
} OutBuf;

/* Grows capacity to at least min_cap (doubling), but never past limit_cap. */
static int OutGrow(OutBuf* o, size_t min_cap, size_t limit_cap) {
  size_t nc = o->cap ? o->cap : 0;
  uint8_t* p;
  if (min_cap > limit_cap) min_cap = limit_cap;
  if (o->cap >= min_cap) return 1;
  if (nc == 0) nc = min_cap;
  while (nc < min_cap) nc = (nc > SIZE_MAX / 2) ? min_cap : nc * 2;
  if (nc > limit_cap) nc = limit_cap;
  p = (uint8_t*)realloc(o->data, nc);
  if (!p) return 0;
  o->data = p;
  o->cap = nc;
  return 1;
}

static void OutFree(OutBuf* o) {
  free(o->data);
  o->data = NULL;
  o->len = o->cap = 0;
}

/* ------------------------------------------------------------------------ */
/* Errors, shaped like node:zlib's.                                           */

enum {
  E_NONE = 0,
  E_DECODE,     /* corrupt stream: "Decompression failed" */
  E_TRUNCATED,  /* "unexpected end of file" */
  E_TOO_LARGE,  /* maxOutputLength exceeded */
  E_ENCODE,     /* "Compression failed" */
  E_OOM,
  E_INIT        /* parameter rejected */
};

typedef struct {
  int kind;
  int code;      /* decoder error code for E_DECODE */
  double limit;  /* maxOutputLength for E_TOO_LARGE */
} ErrInfo;

static napi_value MakeError(napi_env env, const ErrInfo* e) {
  const char* msg = "Unknown error";
  const char* code = "ERR_ABROTLI_UNKNOWN";
  char codebuf[96];
  char msgbuf[96];
  int has_errno = 1;
  int err_no = -1;
  int range = 0;
  napi_value vmsg, vcode, err, verrno;
  switch (e->kind) {
    case E_DECODE:
      msg = "Decompression failed";
      snprintf(codebuf, sizeof(codebuf), "ERR_%s",
               BrotliDecoderErrorString((BrotliDecoderErrorCode)e->code));
      code = codebuf;
      err_no = e->code;
      break;
    case E_TRUNCATED:
      msg = "unexpected end of file";
      code = "Z_BUF_ERROR";
      err_no = -5;
      break;
    case E_TOO_LARGE:
      snprintf(msgbuf, sizeof(msgbuf),
               "Cannot create a Buffer larger than %.0f bytes", e->limit);
      msg = msgbuf;
      code = "ERR_BUFFER_TOO_LARGE";
      has_errno = 0;
      range = 1;
      break;
    case E_ENCODE:
      msg = "Compression failed";
      code = "ERR_BROTLI_COMPRESSION_FAILED";
      err_no = -1;
      break;
    case E_OOM:
      msg = "Out of memory";
      code = "Z_MEM_ERROR";
      err_no = -4;
      break;
    case E_INIT:
      msg = "Initialization failed";
      code = "ERR_ZLIB_INITIALIZATION_FAILED";
      has_errno = 0;
      break;
    default:
      break;
  }
  napi_create_string_utf8(env, msg, NAPI_AUTO_LENGTH, &vmsg);
  napi_create_string_utf8(env, code, NAPI_AUTO_LENGTH, &vcode);
  if (range) {
    napi_create_range_error(env, vcode, vmsg, &err);
  } else {
    napi_create_error(env, vcode, vmsg, &err);
  }
  if (has_errno) {
    napi_create_int32(env, err_no, &verrno);
    napi_set_named_property(env, err, "errno", verrno);
  }
  return err;
}

static void ThrowErr(napi_env env, const ErrInfo* e) {
  napi_throw(env, MakeError(env, e));
}

/* ------------------------------------------------------------------------ */
/* Argument helpers.                                                          */

static const uint8_t kEmpty[1] = {0};

/* Reads a Buffer / TypedArray / DataView / ArrayBuffer without copying. */
static int GetBytes(napi_env env, napi_value v, const uint8_t** data,
                    size_t* len) {
  bool is = false;
  void* p = NULL;
  size_t n = 0;
  if (napi_is_typedarray(env, v, &is) == napi_ok && is) {
    napi_typedarray_type type;
    size_t count = 0, elem = 1;
    if (napi_get_typedarray_info(env, v, &type, &count, &p, NULL, NULL) !=
        napi_ok) {
      return 0;
    }
    switch (type) {
      case napi_int16_array: case napi_uint16_array: elem = 2; break;
      case napi_int32_array: case napi_uint32_array: case napi_float32_array:
        elem = 4; break;
      case napi_float64_array: case napi_bigint64_array:
      case napi_biguint64_array: elem = 8; break;
      default: elem = 1; break;
    }
    n = count * elem;
  } else if (napi_is_dataview(env, v, &is) == napi_ok && is) {
    if (napi_get_dataview_info(env, v, &n, &p, NULL, NULL) != napi_ok) return 0;
  } else if (napi_is_arraybuffer(env, v, &is) == napi_ok && is) {
    if (napi_get_arraybuffer_info(env, v, &p, &n) != napi_ok) return 0;
  } else {
    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE",
                          "input must be a Buffer, TypedArray, DataView or "
                          "ArrayBuffer");
    return 0;
  }
  *data = (n && p) ? (const uint8_t*)p : kEmpty;
  *len = n;
  return 1;
}

typedef struct {
  uint32_t* kv; /* copied, so the JS array need not be kept alive */
  size_t count; /* number of pairs */
} Params;

static int GetParams(napi_env env, napi_value v, Params* out) {
  napi_valuetype t;
  bool is = false;
  napi_typedarray_type type;
  size_t n = 0;
  void* p = NULL;
  out->kv = NULL;
  out->count = 0;
  if (napi_typeof(env, v, &t) != napi_ok) return 0;
  if (t == napi_null || t == napi_undefined) return 1;
  if (napi_is_typedarray(env, v, &is) != napi_ok || !is ||
      napi_get_typedarray_info(env, v, &type, &n, &p, NULL, NULL) != napi_ok ||
      type != napi_uint32_array || (n & 1)) {
    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE",
                          "params must be a Uint32Array of key/value pairs");
    return 0;
  }
  if (n == 0) return 1;
  out->kv = (uint32_t*)malloc(n * sizeof(uint32_t));
  if (!out->kv) {
    ErrInfo e = {E_OOM, 0, 0};
    ThrowErr(env, &e);
    return 0;
  }
  memcpy(out->kv, p, n * sizeof(uint32_t));
  out->count = n / 2;
  return 1;
}

static int GetMaxOut(napi_env env, napi_value v, size_t* max_out,
                     double* limit) {
  double d = 0;
  napi_valuetype t;
  if (napi_typeof(env, v, &t) != napi_ok) return 0;
  if (t == napi_undefined || t == napi_null) {
    *max_out = SIZE_MAX - 1;
    *limit = (double)(SIZE_MAX - 1);
    return 1;
  }
  if (napi_get_value_double(env, v, &d) != napi_ok || !(d >= 0)) {
    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE",
                          "maxOutputLength must be a non-negative number");
    return 0;
  }
  *limit = d;
  *max_out = (d >= (double)(SIZE_MAX - 1)) ? SIZE_MAX - 1 : (size_t)d;
  return 1;
}

static int ParamsHasKey(const Params* p, uint32_t key) {
  size_t i;
  for (i = 0; i < p->count; ++i) {
    if (p->kv[2 * i] == key) return 1;
  }
  return 0;
}

/* Creates an encoder with params applied; NULL with *err set on failure. */
static BrotliEncoderState* NewEncoder(const Params* p, size_t size_hint,
                                      brotli_alloc_func af,
                                      brotli_free_func ff, void* opaque,
                                      ErrInfo* err) {
  size_t i;
  BrotliEncoderState* s = BrotliEncoderCreateInstance(af, ff, opaque);
  if (!s) {
    err->kind = E_OOM;
    return NULL;
  }
  for (i = 0; i < p->count; ++i) {
    if (!BrotliEncoderSetParameter(s, (BrotliEncoderParameter)p->kv[2 * i],
                                   p->kv[2 * i + 1])) {
      BrotliEncoderDestroyInstance(s);
      err->kind = E_INIT;
      return NULL;
    }
  }
  /* abrotli default: quality 10 seeded search on, unless params set it. */
  if (!ParamsHasKey(p, BROTLI_PARAM_Q10_SEEDED_SEARCH)) {
    BrotliEncoderSetParameter(s, BROTLI_PARAM_Q10_SEEDED_SEARCH, 1);
  }
  /* Like BrotliEncoderCompress(): tell the encoder the input size. */
  if (size_hint && !ParamsHasKey(p, BROTLI_PARAM_SIZE_HINT)) {
    BrotliEncoderSetParameter(
        s, BROTLI_PARAM_SIZE_HINT,
        (uint32_t)(size_hint > (1u << 30) ? (1u << 30) : size_hint));
  }
  return s;
}

static BrotliDecoderState* NewDecoder(const Params* p, brotli_alloc_func af,
                                      brotli_free_func ff, void* opaque,
                                      ErrInfo* err) {
  size_t i;
  BrotliDecoderState* s = BrotliDecoderCreateInstance(af, ff, opaque);
  if (!s) {
    err->kind = E_OOM;
    return NULL;
  }
  for (i = 0; i < p->count; ++i) {
    if (!BrotliDecoderSetParameter(s, (BrotliDecoderParameter)p->kv[2 * i],
                                   p->kv[2 * i + 1])) {
      BrotliDecoderDestroyInstance(s);
      err->kind = E_INIT;
      return NULL;
    }
  }
  return s;
}

/* ------------------------------------------------------------------------ */
/* Core loops (run on the main thread or a libuv worker).                     */

/* Encodes in[0..n) with operation op, appending to out. initial_cap is the
   capacity reserved up front when out is empty (0 = grow lazily). */
static int EncodeRun(BrotliEncoderState* s, BrotliEncoderOperation op,
                     const uint8_t* in, size_t n, OutBuf* out,
                     size_t initial_cap, size_t grow_min, size_t max_out,
                     ErrInfo* err) {
  size_t avail_in = n;
  const uint8_t* next_in = in;
  const size_t limit_cap = (max_out == SIZE_MAX - 1) ? SIZE_MAX : max_out + 1;
  if (initial_cap && !OutGrow(out, out->len + initial_cap, limit_cap)) {
    err->kind = E_OOM;
    return 0;
  }
  for (;;) {
    size_t avail_out = out->cap - out->len;
    uint8_t* next_out = out->data ? out->data + out->len : NULL;
    int done;
    if (!BrotliEncoderCompressStream(s, op, &avail_in, &next_in, &avail_out,
                                     &next_out, NULL)) {
      err->kind = E_ENCODE;
      return 0;
    }
    out->len = out->cap - avail_out;
    if (out->len > max_out) {
      err->kind = E_TOO_LARGE;
      return 0;
    }
    if (op == BROTLI_OPERATION_FINISH) {
      done = BrotliEncoderIsFinished(s);
    } else {
      done = (avail_in == 0) && !BrotliEncoderHasMoreOutput(s);
    }
    if (done) return 1;
    if (avail_out == 0) {
      size_t want = out->cap * 2;
      if (want < out->cap + grow_min) want = out->cap + grow_min;
      if (out->cap >= limit_cap) {
        err->kind = E_TOO_LARGE;
        return 0;
      }
      if (!OutGrow(out, want, limit_cap)) {
        err->kind = E_OOM;
        return 0;
      }
    }
  }
}

static int DecodeRun(BrotliDecoderState* s, const uint8_t* in, size_t n,
                     OutBuf* out, size_t initial_cap, size_t grow_min,
                     size_t max_out, int* finished, ErrInfo* err) {
  size_t avail_in = n;
  const uint8_t* next_in = in;
  const size_t limit_cap = (max_out == SIZE_MAX - 1) ? SIZE_MAX : max_out + 1;
  *finished = 0;
  if (initial_cap && !OutGrow(out, out->len + initial_cap, limit_cap)) {
    err->kind = E_OOM;
    return 0;
  }
  for (;;) {
    size_t avail_out = out->cap - out->len;
    uint8_t* next_out = out->data ? out->data + out->len : NULL;
    BrotliDecoderResult r = BrotliDecoderDecompressStream(
        s, &avail_in, &next_in, &avail_out, &next_out, NULL);
    out->len = out->cap - avail_out;
    if (out->len > max_out) {
      err->kind = E_TOO_LARGE;
      return 0;
    }
    switch (r) {
      case BROTLI_DECODER_RESULT_SUCCESS:
        /* Like node:zlib, bytes after the end of the stream are ignored. */
        *finished = 1;
        return 1;
      case BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT:
        return 1;
      case BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT: {
        size_t want = out->cap * 2;
        if (want < out->cap + grow_min) want = out->cap + grow_min;
        if (out->cap >= limit_cap) {
          err->kind = E_TOO_LARGE;
          return 0;
        }
        if (!OutGrow(out, want, limit_cap)) {
          err->kind = E_OOM;
          return 0;
        }
        break;
      }
      default:
        err->kind = E_DECODE;
        err->code = (int)BrotliDecoderGetErrorCode(s);
        return 0;
    }
  }
}

static size_t DecodeInitialCap(size_t n) {
  /* Typical Brotli ratios are 3-8x; start at 4x (at least 16 KiB, at most
     256 MiB so huge inputs do not reserve gigabytes up front). */
  const size_t kMax = (size_t)256 << 20;
  size_t c = (n > kMax / 4) ? kMax : n * 4;
  return c < 16384 ? 16384 : c;
}

/* ------------------------------------------------------------------------ */
/* Handing output to JS.                                                      */

static void FreeExternal(napi_env env, void* data, void* hint) {
  (void)env;
  (void)hint;
  free(data);
}

/* Takes ownership of out's memory in every case. */
static napi_value OutToBuffer(napi_env env, OutBuf* out, size_t copy_max) {
  napi_value buf = NULL;
  napi_status st;
  if (out->len <= copy_max) {
    void* dst = NULL;
    st = napi_create_buffer_copy(env, out->len, out->len ? out->data : kEmpty,
                                 &dst, &buf);
    OutFree(out);
    return st == napi_ok ? buf : NULL;
  }
  if (out->cap > out->len) {
    uint8_t* p = (uint8_t*)realloc(out->data, out->len);
    if (p) {
      out->data = p;
      out->cap = out->len;
    }
  }
  st = napi_create_external_buffer(env, out->len, out->data, FreeExternal,
                                   NULL, &buf);
  if (st == napi_ok) {
    out->data = NULL;
    out->len = out->cap = 0;
    return buf;
  }
  /* External buffers may be disallowed (e.g. Electron's sandbox). */
  {
    void* dst = NULL;
    bool pending = false;
    napi_is_exception_pending(env, &pending);
    if (pending) {
      napi_value ignored;
      napi_get_and_clear_last_exception(env, &ignored);
    }
    st = napi_create_buffer_copy(env, out->len, out->data, &dst, &buf);
  }
  OutFree(out);
  return st == napi_ok ? buf : NULL;
}

static napi_value PendingOrOomError(napi_env env) {
  bool pending = false;
  napi_value err = NULL;
  if (napi_is_exception_pending(env, &pending) == napi_ok && pending &&
      napi_get_and_clear_last_exception(env, &err) == napi_ok && err) {
    return err;
  }
  {
    ErrInfo oom = {E_OOM, 0, 0};
    return MakeError(env, &oom);
  }
}

/* ------------------------------------------------------------------------ */
/* One-shot jobs (sync and async).                                            */

typedef struct {
  int encode;
  BrotliEncoderState* enc;
  BrotliDecoderState* dec;
  const uint8_t* in;
  size_t in_len;
  size_t max_out;
  OutBuf out;
  ErrInfo err;
  napi_ref in_ref;
  napi_ref cb_ref;
  napi_async_work work;
} Job;

static void JobFree(napi_env env, Job* j) {
  if (j->enc) BrotliEncoderDestroyInstance(j->enc);
  if (j->dec) BrotliDecoderDestroyInstance(j->dec);
  OutFree(&j->out);
  if (env) {
    if (j->in_ref) napi_delete_reference(env, j->in_ref);
    if (j->cb_ref) napi_delete_reference(env, j->cb_ref);
    if (j->work) napi_delete_async_work(env, j->work);
  }
  free(j);
}

static void JobRun(Job* j) {
  if (j->encode) {
    size_t bound = BrotliEncoderMaxCompressedSize(j->in_len);
    /* Reserve the worst case once, as BrotliEncoderCompress() does; pages
       that are never written are not committed, and the result is shrunk. */
    size_t initial = bound ? bound : 65536;
    if (initial > j->max_out + 1 && j->max_out != SIZE_MAX - 1) {
      initial = j->max_out + 1;
    }
    EncodeRun(j->enc, BROTLI_OPERATION_FINISH, j->in, j->in_len, &j->out,
              initial, 65536, j->max_out, &j->err);
  } else {
    int finished = 0;
    size_t initial = DecodeInitialCap(j->in_len);
    if (initial > j->max_out + 1 && j->max_out != SIZE_MAX - 1) {
      initial = j->max_out + 1;
    }
    if (DecodeRun(j->dec, j->in, j->in_len, &j->out, initial, 65536,
                  j->max_out, &finished, &j->err) &&
        !finished) {
      j->err.kind = E_TRUNCATED;
    }
  }
  /* Free the (possibly large) coder state as soon as it is done with. */
  if (j->enc) {
    BrotliEncoderDestroyInstance(j->enc);
    j->enc = NULL;
  }
  if (j->dec) {
    BrotliDecoderDestroyInstance(j->dec);
    j->dec = NULL;
  }
}

/* Parses (input, params, maxOutputLength) and creates the coder state on the
   calling thread, so parameter errors are thrown synchronously. */
static Job* JobCreate(napi_env env, napi_value* argv, int encode) {
  Params p;
  ErrInfo e = {E_NONE, 0, 0};
  double limit = 0;
  Job* j = (Job*)calloc(1, sizeof(Job));
  if (!j) {
    e.kind = E_OOM;
    ThrowErr(env, &e);
    return NULL;
  }
  j->encode = encode;
  if (!GetBytes(env, argv[0], &j->in, &j->in_len) ||
      !GetParams(env, argv[1], &p)) {
    free(j);
    return NULL;
  }
  if (!GetMaxOut(env, argv[2], &j->max_out, &limit)) {
    free(p.kv);
    free(j);
    return NULL;
  }
  j->err.limit = limit;
  if (encode) {
    j->enc = NewEncoder(&p, j->in_len, NULL, NULL, NULL, &e);
  } else {
    j->dec = NewDecoder(&p, NULL, NULL, NULL, &e);
  }
  free(p.kv);
  if (e.kind != E_NONE) {
    ThrowErr(env, &e);
    free(j);
    return NULL;
  }
  return j;
}

static napi_value OneShotSync(napi_env env, napi_callback_info info,
                              int encode) {
  size_t argc = 3;
  napi_value argv[3];
  napi_value result;
  Job* j;
  CHECK_NAPI(env, napi_get_cb_info(env, info, &argc, argv, NULL, NULL));
  if (argc < 3) {
    napi_throw_type_error(env, "ERR_MISSING_ARGS", "expected 3 arguments");
    return NULL;
  }
  j = JobCreate(env, argv, encode);
  if (!j) return NULL;
  JobRun(j);
  if (j->err.kind != E_NONE) {
    ThrowErr(env, &j->err);
    JobFree(env, j);
    return NULL;
  }
  result = OutToBuffer(env, &j->out, ABROTLI_SYNC_COPY_MAX);
  JobFree(env, j);
  return result;
}

static napi_value CompressSync(napi_env env, napi_callback_info info) {
  return OneShotSync(env, info, 1);
}

static napi_value DecompressSync(napi_env env, napi_callback_info info) {
  return OneShotSync(env, info, 0);
}

static void JobExecute(napi_env env, void* data) {
  (void)env;
  JobRun((Job*)data);
}

static void JobComplete(napi_env env, napi_status status, void* data) {
  Job* j = (Job*)data;
  napi_value cb, global, argv[2];
  if (status == napi_ok &&
      napi_get_reference_value(env, j->cb_ref, &cb) == napi_ok && cb) {
    napi_get_global(env, &global);
    if (j->err.kind != E_NONE) {
      argv[0] = MakeError(env, &j->err);
      napi_call_function(env, global, cb, 1, argv, NULL);
    } else {
      napi_get_null(env, &argv[0]);
      argv[1] = OutToBuffer(env, &j->out, ABROTLI_ASYNC_COPY_MAX);
      if (argv[1]) {
        napi_call_function(env, global, cb, 2, argv, NULL);
      } else {
        argv[0] = PendingOrOomError(env);
        napi_call_function(env, global, cb, 1, argv, NULL);
      }
    }
  }
  JobFree(env, j);
}

static napi_value OneShotAsync(napi_env env, napi_callback_info info,
                               int encode) {
  size_t argc = 4;
  napi_value argv[4];
  napi_value name;
  napi_valuetype t;
  Job* j;
  CHECK_NAPI(env, napi_get_cb_info(env, info, &argc, argv, NULL, NULL));
  if (argc < 4 || napi_typeof(env, argv[3], &t) != napi_ok ||
      t != napi_function) {
    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE",
                          "callback must be a function");
    return NULL;
  }
  j = JobCreate(env, argv, encode);
  if (!j) return NULL;
  if (napi_create_reference(env, argv[0], 1, &j->in_ref) != napi_ok ||
      napi_create_reference(env, argv[3], 1, &j->cb_ref) != napi_ok ||
      napi_create_string_utf8(env, encode ? "abrotli:compress"
                                          : "abrotli:decompress",
                              NAPI_AUTO_LENGTH, &name) != napi_ok ||
      napi_create_async_work(env, NULL, name, JobExecute, JobComplete, j,
                             &j->work) != napi_ok ||
      napi_queue_async_work(env, j->work) != napi_ok) {
    JobFree(env, j);
    ThrowLastError(env, "failed to queue async work");
    return NULL;
  }
  return NULL;
}

static napi_value CompressAsync(napi_env env, napi_callback_info info) {
  return OneShotAsync(env, info, 1);
}

static napi_value DecompressAsync(napi_env env, napi_callback_info info) {
  return OneShotAsync(env, info, 0);
}

/* ------------------------------------------------------------------------ */
/* Streaming Encoder / Decoder classes.                                       */

/* Allocation tracking, so V8 sees the coder's memory and collects abandoned
   streams in time (node:zlib does the same). The size is stored in a 16-byte
   header, which keeps malloc's 16-byte alignment. */
#define ABROTLI_HDR 16

typedef struct {
  int64_t bytes;    /* currently allocated by the coder */
  int64_t reported; /* last value passed to napi_adjust_external_memory */
} MemTrack;

static void* TrackedAlloc(void* opaque, size_t size) {
  uint8_t* p;
  if (size > SIZE_MAX - ABROTLI_HDR) return NULL;
  p = (uint8_t*)malloc(size + ABROTLI_HDR);
  if (!p) return NULL;
  memcpy(p, &size, sizeof(size));
  ((MemTrack*)opaque)->bytes += (int64_t)size;
  return p + ABROTLI_HDR;
}

static void TrackedFree(void* opaque, void* address) {
  uint8_t* p;
  size_t size;
  if (!address) return;
  p = (uint8_t*)address - ABROTLI_HDR;
  memcpy(&size, p, sizeof(size));
  ((MemTrack*)opaque)->bytes -= (int64_t)size;
  free(p);
}

static void ReportMemory(napi_env env, MemTrack* m) {
  int64_t delta = m->bytes - m->reported;
  if (delta != 0) {
    int64_t ignored;
    if (napi_adjust_external_memory(env, delta, &ignored) == napi_ok) {
      m->reported = m->bytes;
    }
  }
}

typedef struct {
  int encode;
  BrotliEncoderState* enc;
  BrotliDecoderState* dec;
  MemTrack mem;
  napi_env env;
  napi_ref wrapper; /* weak; strong while an operation is in flight */
  int busy;
  int finalized; /* JS object gone; free when the in-flight op completes */
  int finished;  /* decoder reached the end of the stream */
  /* Current operation. */
  BrotliEncoderOperation op;
  const uint8_t* in;
  size_t in_len;
  size_t chunk;
  OutBuf out;
  ErrInfo err;
  napi_ref in_ref;
  napi_ref cb_ref;
  napi_async_work work;
} Coder;

static void CoderCloseState(napi_env env, Coder* c) {
  if (c->enc) BrotliEncoderDestroyInstance(c->enc);
  if (c->dec) BrotliDecoderDestroyInstance(c->dec);
  c->enc = NULL;
  c->dec = NULL;
  if (env) ReportMemory(env, &c->mem);
}

static void CoderDestroy(napi_env env, Coder* c) {
  CoderCloseState(env, c);
  OutFree(&c->out);
  if (c->wrapper) napi_delete_reference(env, c->wrapper);
  free(c);
}

static void CoderFinalize(napi_env env, void* data, void* hint) {
  Coder* c = (Coder*)data;
  (void)hint;
  if (c->busy) {
    c->finalized = 1; /* CoderComplete frees it */
    return;
  }
  CoderDestroy(env, c);
}

static napi_value CoderNew(napi_env env, napi_callback_info info, int encode) {
  size_t argc = 1;
  napi_value argv[1], self;
  Params p;
  ErrInfo e = {E_NONE, 0, 0};
  Coder* c;
  CHECK_NAPI(env, napi_get_cb_info(env, info, &argc, argv, &self, NULL));
  if (argc < 1) napi_get_null(env, &argv[0]);
  if (!GetParams(env, argv[0], &p)) return NULL;
  c = (Coder*)calloc(1, sizeof(Coder));
  if (!c) {
    free(p.kv);
    e.kind = E_OOM;
    ThrowErr(env, &e);
    return NULL;
  }
  c->encode = encode;
  c->env = env;
  if (encode) {
    c->enc = NewEncoder(&p, 0, TrackedAlloc, TrackedFree, &c->mem, &e);
  } else {
    c->dec = NewDecoder(&p, TrackedAlloc, TrackedFree, &c->mem, &e);
  }
  free(p.kv);
  if (e.kind != E_NONE) {
    free(c);
    ThrowErr(env, &e);
    return NULL;
  }
  if (napi_wrap(env, self, c, CoderFinalize, NULL, &c->wrapper) != napi_ok) {
    CoderCloseState(NULL, c);
    free(c);
    ThrowLastError(env, "napi_wrap failed");
    return NULL;
  }
  ReportMemory(env, &c->mem);
  return self;
}

static napi_value EncoderNew(napi_env env, napi_callback_info info) {
  return CoderNew(env, info, 1);
}

static napi_value DecoderNew(napi_env env, napi_callback_info info) {
  return CoderNew(env, info, 0);
}

static void CoderExecute(napi_env env, void* data) {
  Coder* c = (Coder*)data;
  (void)env;
  if (c->encode) {
    EncodeRun(c->enc, c->op, c->in, c->in_len, &c->out, 0, c->chunk,
              SIZE_MAX - 1, &c->err);
  } else {
    int finished = 0;
    if (DecodeRun(c->dec, c->in, c->in_len, &c->out, 0, c->chunk,
                  SIZE_MAX - 1, &finished, &c->err)) {
      c->finished = finished;
    }
  }
}

static void CoderComplete(napi_env env, napi_status status, void* data) {
  Coder* c = (Coder*)data;
  napi_value cb = NULL, self = NULL, argv[3];
  uint32_t refs;
  int call = 0;
  c->busy = 0;
  if (c->in_ref) napi_delete_reference(env, c->in_ref);
  c->in_ref = NULL;
  if (c->work) napi_delete_async_work(env, c->work);
  c->work = NULL;
  if (c->cb_ref) {
    if (status == napi_ok && !c->finalized) {
      napi_get_reference_value(env, c->cb_ref, &cb);
    }
    napi_delete_reference(env, c->cb_ref);
    c->cb_ref = NULL;
  }
  ReportMemory(env, &c->mem);
  if (cb) {
    if (c->err.kind != E_NONE) {
      argv[0] = MakeError(env, &c->err);
      c->err.kind = E_NONE;
      call = 1;
    } else {
      napi_get_null(env, &argv[0]);
      argv[1] = OutToBuffer(env, &c->out, ABROTLI_ASYNC_COPY_MAX);
      if (argv[1]) {
        napi_get_boolean(env, c->finished != 0, &argv[2]);
        call = 3;
      } else {
        argv[0] = PendingOrOomError(env);
        call = 1;
      }
    }
  }
  OutFree(&c->out);
  if (c->finalized) {
    CoderDestroy(env, c);
    return;
  }
  napi_get_reference_value(env, c->wrapper, &self);
  napi_reference_unref(env, c->wrapper, &refs);
  if (call) {
    if (!self) napi_get_global(env, &self);
    napi_call_function(env, self, cb, (size_t)call, argv, NULL);
  }
}

/* process(input, [op,] cb): op only for the encoder. */
static napi_value CoderProcess(napi_env env, napi_callback_info info) {
  size_t argc = 4;
  napi_value argv[4], self, name;
  napi_valuetype t;
  Coder* c = NULL;
  size_t cb_idx;
  uint32_t refs;
  CHECK_NAPI(env, napi_get_cb_info(env, info, &argc, argv, &self, NULL));
  CHECK_NAPI(env, napi_unwrap(env, self, (void**)&c));
  cb_idx = c->encode ? 2 : 1;
  if (argc <= cb_idx || napi_typeof(env, argv[cb_idx], &t) != napi_ok ||
      t != napi_function) {
    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE",
                          "callback must be a function");
    return NULL;
  }
  if (c->busy) {
    napi_throw_error(env, "ERR_ABROTLI_BUSY",
                     "an operation is already in progress");
    return NULL;
  }
  if (!c->enc && !c->dec) {
    napi_throw_error(env, "ERR_ABROTLI_CLOSED", "the stream is closed");
    return NULL;
  }
  if (!GetBytes(env, argv[0], &c->in, &c->in_len)) return NULL;
  c->op = BROTLI_OPERATION_PROCESS;
  if (c->encode) {
    uint32_t op = 0;
    if (napi_get_value_uint32(env, argv[1], &op) != napi_ok ||
        op > BROTLI_OPERATION_EMIT_METADATA) {
      napi_throw_range_error(env, "ERR_OUT_OF_RANGE", "invalid operation");
      return NULL;
    }
    c->op = (BrotliEncoderOperation)op;
  }
  if (argc > cb_idx + 1) {
    uint32_t chunk = 0;
    if (napi_get_value_uint32(env, argv[cb_idx + 1], &chunk) != napi_ok) {
      napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE",
                            "chunkSize must be a uint32");
      return NULL;
    }
    c->chunk = chunk;
  }
  if (c->chunk < 64) c->chunk = 16384;
  c->err.kind = E_NONE;
  if (napi_create_reference(env, argv[0], 1, &c->in_ref) != napi_ok ||
      napi_create_reference(env, argv[cb_idx], 1, &c->cb_ref) != napi_ok ||
      napi_create_string_utf8(env, c->encode ? "abrotli:encode"
                                             : "abrotli:decode",
                              NAPI_AUTO_LENGTH, &name) != napi_ok ||
      napi_create_async_work(env, NULL, name, CoderExecute, CoderComplete, c,
                             &c->work) != napi_ok) {
    if (c->in_ref) napi_delete_reference(env, c->in_ref);
    if (c->cb_ref) napi_delete_reference(env, c->cb_ref);
    c->in_ref = c->cb_ref = NULL;
    ThrowLastError(env, "failed to create async work");
    return NULL;
  }
  /* Keep the JS object (and so this Coder) alive while the work runs. */
  napi_reference_ref(env, c->wrapper, &refs);
  c->busy = 1;
  if (napi_queue_async_work(env, c->work) != napi_ok) {
    c->busy = 0;
    napi_reference_unref(env, c->wrapper, &refs);
    napi_delete_async_work(env, c->work);
    napi_delete_reference(env, c->in_ref);
    napi_delete_reference(env, c->cb_ref);
    c->work = NULL;
    c->in_ref = c->cb_ref = NULL;
    ThrowLastError(env, "failed to queue async work");
  }
  return NULL;
}

/* close(): frees the coder state now. Returns false if an operation is in
   flight (the state is then freed when the object is collected). */
static napi_value CoderClose(napi_env env, napi_callback_info info) {
  napi_value self, result;
  Coder* c = NULL;
  CHECK_NAPI(env, napi_get_cb_info(env, info, NULL, NULL, &self, NULL));
  CHECK_NAPI(env, napi_unwrap(env, self, (void**)&c));
  if (c->busy) {
    napi_get_boolean(env, false, &result);
    return result;
  }
  CoderCloseState(env, c);
  napi_get_boolean(env, true, &result);
  return result;
}

/* ------------------------------------------------------------------------ */
/* Module init.                                                               */

static void SetU32(napi_env env, napi_value obj, const char* name,
                   int64_t value) {
  napi_value v;
  napi_create_int64(env, value, &v);
  napi_set_named_property(env, obj, name, v);
}

static napi_value MakeConstants(napi_env env) {
  napi_value c;
  int code;
  char key[96];
  napi_create_object(env, &c);
#define K(name) SetU32(env, c, #name, (int64_t)(name))
  SetU32(env, c, "BROTLI_DECODE", 8);
  SetU32(env, c, "BROTLI_ENCODE", 9);
  K(BROTLI_OPERATION_PROCESS);
  K(BROTLI_OPERATION_FLUSH);
  K(BROTLI_OPERATION_FINISH);
  K(BROTLI_OPERATION_EMIT_METADATA);
  K(BROTLI_PARAM_MODE);
  K(BROTLI_MODE_GENERIC);
  K(BROTLI_MODE_TEXT);
  K(BROTLI_MODE_FONT);
  K(BROTLI_DEFAULT_MODE);
  K(BROTLI_PARAM_QUALITY);
  K(BROTLI_MIN_QUALITY);
  K(BROTLI_MAX_QUALITY);
  K(BROTLI_DEFAULT_QUALITY);
  K(BROTLI_PARAM_LGWIN);
  K(BROTLI_MIN_WINDOW_BITS);
  K(BROTLI_MAX_WINDOW_BITS);
  K(BROTLI_LARGE_MAX_WINDOW_BITS);
  K(BROTLI_DEFAULT_WINDOW);
  K(BROTLI_PARAM_LGBLOCK);
  K(BROTLI_MIN_INPUT_BLOCK_BITS);
  K(BROTLI_MAX_INPUT_BLOCK_BITS);
  K(BROTLI_PARAM_DISABLE_LITERAL_CONTEXT_MODELING);
  K(BROTLI_PARAM_SIZE_HINT);
  K(BROTLI_PARAM_LARGE_WINDOW);
  K(BROTLI_PARAM_NPOSTFIX);
  K(BROTLI_PARAM_NDIRECT);
  /* Encoder parameters newer than the Brotli release bundled with Node.js. */
  K(BROTLI_PARAM_STREAM_OFFSET);
  K(BROTLI_PARAM_BASE64_MODE);
  K(BROTLI_PARAM_MAX_BASE64_REGIONS);
  K(BROTLI_PARAM_SIMD_HASHER);
  K(BROTLI_PARAM_HASHER_OPT);
  K(BROTLI_PARAM_MIN_BASE64_REGION_LEN);
  /* abrotli-specific encoder parameter (not in upstream Brotli). */
  K(BROTLI_PARAM_Q10_SEEDED_SEARCH);
  K(BROTLI_SIMD_HASHER_DEFAULT);
  K(BROTLI_SIMD_HASHER_ENABLE);
  K(BROTLI_SIMD_HASHER_DISABLE);
  K(BROTLI_DECODER_RESULT_ERROR);
  K(BROTLI_DECODER_RESULT_SUCCESS);
  K(BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT);
  K(BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT);
  K(BROTLI_DECODER_PARAM_DISABLE_RING_BUFFER_REALLOCATION);
  K(BROTLI_DECODER_PARAM_LARGE_WINDOW);
#undef K
  /* BROTLI_DECODER_NO_ERROR .. BROTLI_DECODER_ERROR_UNREACHABLE, named by
     the library itself. */
  for (code = 3; code >= -31; --code) {
    const char* s = BrotliDecoderErrorString((BrotliDecoderErrorCode)code);
    if (strcmp(s, "INVALID") == 0) continue;
    snprintf(key, sizeof(key), "BROTLI_DECODER%s", s);
    SetU32(env, c, key, code);
  }
  napi_object_freeze(env, c);
  return c;
}

static napi_value DefineCoderClass(napi_env env, const char* name,
                                   napi_callback ctor) {
  napi_value cls;
  napi_property_descriptor methods[] = {
      {"process", NULL, CoderProcess, NULL, NULL, NULL, napi_default, NULL},
      {"close", NULL, CoderClose, NULL, NULL, NULL, napi_default, NULL},
  };
  if (napi_define_class(env, name, NAPI_AUTO_LENGTH, ctor, NULL,
                        sizeof(methods) / sizeof(methods[0]), methods,
                        &cls) != napi_ok) {
    return NULL;
  }
  return cls;
}

static napi_value Init(napi_env env, napi_value exports) {
  napi_value v;
  char version[32];
  uint32_t ver = BrotliEncoderVersion();
  napi_property_descriptor fns[] = {
      {"compressSync", NULL, CompressSync, NULL, NULL, NULL, napi_default,
       NULL},
      {"decompressSync", NULL, DecompressSync, NULL, NULL, NULL, napi_default,
       NULL},
      {"compress", NULL, CompressAsync, NULL, NULL, NULL, napi_default, NULL},
      {"decompress", NULL, DecompressAsync, NULL, NULL, NULL, napi_default,
       NULL},
  };
  CHECK_NAPI(env, napi_define_properties(env, exports,
                                         sizeof(fns) / sizeof(fns[0]), fns));
  v = DefineCoderClass(env, "Encoder", EncoderNew);
  if (!v) return NULL;
  napi_set_named_property(env, exports, "Encoder", v);
  v = DefineCoderClass(env, "Decoder", DecoderNew);
  if (!v) return NULL;
  napi_set_named_property(env, exports, "Decoder", v);
  napi_set_named_property(env, exports, "constants", MakeConstants(env));
  snprintf(version, sizeof(version), "%u.%u.%u", (unsigned)(ver >> 24),
           (unsigned)((ver >> 12) & 0xFFF), (unsigned)(ver & 0xFFF));
  napi_create_string_utf8(env, version, NAPI_AUTO_LENGTH, &v);
  napi_set_named_property(env, exports, "version", v);
  napi_create_string_utf8(env, ABROTLI_NODE_ISA, NAPI_AUTO_LENGTH, &v);
  napi_set_named_property(env, exports, "isa", v);
  return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, Init)
