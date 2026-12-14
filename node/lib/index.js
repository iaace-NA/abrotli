'use strict';
// abrotli: the Brotli part of the node:zlib API, backed by the abrotli addon.

const { Transform, finished: eos } = require('stream');
const { Buffer, kMaxLength } = require('buffer');
const { types, inspect } = require('util');
const { binding, pin, isa, cpuFeatures } = require('./loader');

const constants = binding.constants;
const {
  BROTLI_OPERATION_PROCESS,
  BROTLI_OPERATION_FLUSH,
  BROTLI_OPERATION_FINISH,
  BROTLI_OPERATION_EMIT_METADATA,
} = constants;

// Same rule as node:zlib: a key is valid if it is an index up to the
// largest Brotli encoder parameter (decoder keys are a subset of that range).
// abrotli's own parameters sit far above that range and are accepted by name.
const kAbrotliParams = new Set([constants.BROTLI_PARAM_Q10_SEEDED_SEARCH]);
const kMaxBrotliParam = Math.max(
  ...Object.entries(constants).map(([k, v]) =>
    (k.startsWith('BROTLI_PARAM_') && !kAbrotliParams.has(v) ? v : 0)));
const kMinChunk = 64;
const kDefaultChunk = 16 * 1024;

// --- errors (shaped like Node's internal errors) ---------------------------

function makeError(Base, code, message) {
  const err = new Base(message);
  Object.defineProperty(err, 'code', {
    value: code, enumerable: true, writable: true, configurable: true,
  });
  // `${name} [${code}]` in stack traces, as Node's own errors print.
  err.name = `${Base.name} [${code}]`;
  void err.stack;
  delete err.name;
  return err;
}

function describeReceived(value) {
  if (value == null) return ` Received ${value}`;
  if (typeof value === 'function') {
    return ` Received function ${value.name || '<anonymous>'}`;
  }
  if (typeof value === 'object') {
    const ctor = value.constructor && value.constructor.name;
    return ctor ? ` Received an instance of ${ctor}` : ` Received ${inspect(value, { depth: -1 })}`;
  }
  let shown = inspect(value, { colors: false });
  if (shown.length > 28) shown = `${shown.slice(0, 25)}...`;
  return ` Received type ${typeof value} (${shown})`;
}

function invalidArgType(name, expected, value) {
  const kind = name.includes('.') ? 'property' : 'argument';
  return makeError(TypeError, 'ERR_INVALID_ARG_TYPE',
    `The "${name}" ${kind} must be ${expected}.${describeReceived(value)}`);
}

function outOfRange(name, range, value) {
  return makeError(RangeError, 'ERR_OUT_OF_RANGE',
    `The value of "${name}" is out of range. It must be ${range}. Received ${inspect(value)}`);
}

// --- argument handling ------------------------------------------------------

function toInput(buffer) {
  if (typeof buffer === 'string') return Buffer.from(buffer, 'utf8');
  if (ArrayBuffer.isView(buffer)) return buffer;
  if (types.isAnyArrayBuffer(buffer)) return new Uint8Array(buffer);
  throw invalidArgType('buffer',
    'of type string or an instance of Buffer, TypedArray, DataView, or ArrayBuffer',
    buffer);
}

// Returns def when value is undefined/NaN, else validates it as node:zlib does.
function rangeOrDefault(value, name, lower, upper, def) {
  if (value === undefined || Number.isNaN(value)) return def;
  if (typeof value !== 'number') throw invalidArgType(name, 'of type number', value);
  if (!Number.isFinite(value) && upper !== Infinity) {
    throw outOfRange(name, 'a finite number', value);
  }
  if (value < lower || value > upper) {
    const range = upper === Infinity ? `>= ${lower}` : `>= ${lower} and <= ${upper}`;
    throw outOfRange(name, range, value);
  }
  return value;
}

function parseOptions(opts) {
  if (opts == null) opts = {};
  else if (typeof opts !== 'object') throw invalidArgType('options', 'of type object', opts);
  const chunkSize = rangeOrDefault(opts.chunkSize, 'options.chunkSize',
    kMinChunk, 0xFFFFFFFF, kDefaultChunk);
  const flush = rangeOrDefault(opts.flush, 'options.flush',
    BROTLI_OPERATION_PROCESS, BROTLI_OPERATION_EMIT_METADATA, BROTLI_OPERATION_PROCESS);
  const finishFlush = rangeOrDefault(opts.finishFlush, 'options.finishFlush',
    BROTLI_OPERATION_PROCESS, BROTLI_OPERATION_EMIT_METADATA, BROTLI_OPERATION_FINISH);
  const maxOutputLength = rangeOrDefault(opts.maxOutputLength, 'options.maxOutputLength',
    1, kMaxLength, kMaxLength);
  let params = null;
  if (opts.params != null) {
    if (typeof opts.params !== 'object') {
      throw invalidArgType('options.params', 'of type object', opts.params);
    }
    const kv = [];
    for (const key of Object.keys(opts.params)) {
      const k = Number(key);
      if (!Number.isInteger(k) || k < 0 || (k > kMaxBrotliParam && !kAbrotliParams.has(k))) {
        throw makeError(RangeError, 'ERR_BROTLI_INVALID_PARAM',
          `${key} is not a valid Brotli parameter`);
      }
      const value = opts.params[key];
      if (typeof value !== 'number' && typeof value !== 'boolean') {
        throw invalidArgType(`options.params[key]`, 'of type number', value);
      }
      kv.push(k, Number(value) >>> 0);
    }
    if (kv.length) params = Uint32Array.from(kv);
  }
  return { chunkSize, flush, finishFlush, maxOutputLength, params };
}

function validateCallback(callback) {
  if (typeof callback !== 'function') {
    throw invalidArgType('callback', 'of type function', callback);
  }
}

function prepareAsyncInput(input) {
  const ab = ArrayBuffer.isView(input) ? input.buffer : input;
  if (ab && (ab.resizable || ab.growable)) {
    input = ArrayBuffer.isView(input)
      ? Buffer.from(new Uint8Array(input.buffer, input.byteOffset, input.byteLength))
      : Buffer.from(new Uint8Array(ab));
  }
  const handle = pin.pin(input);
  return {
    input,
    release: () => pin.release(handle),
  };
}

// --- one-shot API -----------------------------------------------------------

function brotliCompressSync(buffer, opts) {
  const input = toInput(buffer);
  const o = parseOptions(opts);
  return binding.compressSync(input, o.params, o.maxOutputLength);
}

function brotliDecompressSync(buffer, opts) {
  const input = toInput(buffer);
  const o = parseOptions(opts);
  return binding.decompressSync(input, o.params, o.maxOutputLength);
}

function brotliCompress(buffer, opts, callback) {
  if (typeof opts === 'function') {
    callback = opts;
    opts = {};
  }
  validateCallback(callback);
  const rawInput = toInput(buffer);
  const o = parseOptions(opts);
  const { input, release } = prepareAsyncInput(rawInput);
  try {
    binding.compress(input, o.params, o.maxOutputLength, (err, res) => {
      release();
      callback(err, res);
    });
  } catch (err) {
    release();
    throw err;
  }
}

function brotliDecompress(buffer, opts, callback) {
  if (typeof opts === 'function') {
    callback = opts;
    opts = {};
  }
  validateCallback(callback);
  const rawInput = toInput(buffer);
  const o = parseOptions(opts);
  const { input, release } = prepareAsyncInput(rawInput);
  try {
    binding.decompress(input, o.params, o.maxOutputLength, (err, res) => {
      release();
      callback(err, res);
    });
  } catch (err) {
    release();
    throw err;
  }
}

function brotliCompressAsync(buffer, opts) {
  return new Promise((resolve, reject) => {
    brotliCompress(buffer, opts, (err, result) => (err ? reject(err) : resolve(result)));
  });
}

function brotliDecompressAsync(buffer, opts) {
  return new Promise((resolve, reject) => {
    brotliDecompress(buffer, opts, (err, result) => (err ? reject(err) : resolve(result)));
  });
}

// --- streams ----------------------------------------------------------------

// Zero-length marker buffers written by flush(kind); recognized by identity.
const kFlushBuffers = [];
for (let op = 0; op <= BROTLI_OPERATION_EMIT_METADATA; op++) kFlushBuffers[op] = Buffer.alloc(0);

class BrotliBase extends Transform {
  constructor(opts, encode) {
    if (opts && typeof opts === 'object' && opts.maxOutputLength !== undefined) {
      throw makeError(TypeError, 'ERR_INVALID_ARG_VALUE',
        'The property "options.maxOutputLength" is not supported for streams');
    }
    const o = parseOptions(opts);
    super({ autoDestroy: true, ...(opts || {}) });
    this._encode = encode;
    this._handle = encode ? new binding.Encoder(o.params) : new binding.Decoder(o.params);
    this._flushFlag = o.flush;
    this._finishFlushFlag = o.finishFlush;
    this._chunkSize = o.chunkSize;
    this._streamEnded = false; // decoder saw the end of the Brotli stream
    this.bytesWritten = 0;
  }

  get _closed() {
    return this._handle === null;
  }

  _run(chunk, op, cb) {
    const handle = this._handle;
    if (handle === null) {
      cb(makeError(Error, 'ERR_STREAM_DESTROYED', 'Cannot call write after a stream was destroyed'));
      return;
    }
    this.bytesWritten += chunk.byteLength;
    const { input, release } = prepareAsyncInput(chunk);
    const done = (err, out, streamEnded) => {
      release();
      if (this.destroyed) {
        this._closeHandle();
        return;
      }
      if (err) {
        this._closeHandle();
        cb(err);
        return;
      }
      if (streamEnded) this._streamEnded = true;
      if (out.length) this.push(out);
      cb();
    };
    try {
      if (this._encode) handle.process(input, op, done, this._chunkSize);
      else handle.process(input, done, this._chunkSize);
    } catch (err) {
      release();
      throw err;
    }
  }

  _transform(chunk, encoding, cb) {
    let op = this._flushFlag;
    const marker = kFlushBuffers.indexOf(chunk);
    if (marker !== -1) op = marker;
    this._run(chunk, op, cb);
  }

  _flush(cb) {
    this._run(kFlushBuffers[this._finishFlushFlag], this._finishFlushFlag, (err) => {
      if (err) return cb(err);
      if (!this._encode && !this._streamEnded &&
          this._finishFlushFlag === BROTLI_OPERATION_FINISH) {
        const e = makeError(Error, 'Z_BUF_ERROR', 'unexpected end of file');
        e.errno = -5;
        return cb(e);
      }
      this._closeHandle();
      cb();
    });
  }

  flush(kind, callback) {
    if (typeof kind === 'function' || (kind === undefined && !callback)) {
      callback = kind;
      kind = BROTLI_OPERATION_FLUSH;
    }
    if (this.writableFinished) {
      if (callback) process.nextTick(callback);
    } else if (this.writableEnded) {
      if (callback) this.once('end', callback);
    } else {
      this.write(kFlushBuffers[kind], '', callback);
    }
  }

  close(callback) {
    if (callback) eos(this, callback);
    this.destroy();
  }

  _closeHandle() {
    if (this._handle !== null) {
      // false while an operation is in flight; the state is then freed when
      // the handle is garbage collected.
      this._handle.close();
      this._handle = null;
    }
  }

  _destroy(err, cb) {
    this._closeHandle();
    cb(err);
  }
}

class BrotliCompress extends BrotliBase {
  constructor(opts) {
    super(opts, true);
  }
}

class BrotliDecompress extends BrotliBase {
  constructor(opts) {
    super(opts, false);
  }
}

function createBrotliCompress(opts) {
  return new BrotliCompress(opts);
}

function createBrotliDecompress(opts) {
  return new BrotliDecompress(opts);
}

module.exports = {
  brotliCompressSync,
  brotliDecompressSync,
  brotliCompress,
  brotliDecompress,
  brotliCompressAsync,
  brotliDecompressAsync,
  createBrotliCompress,
  createBrotliDecompress,
  BrotliCompress,
  BrotliDecompress,
  constants,
  isa,
  version: binding.version,
  cpuFeatures,
};
