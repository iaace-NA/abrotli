/// <reference types="node" />
import { Transform, TransformOptions } from 'stream';

export type InputType = string | ArrayBuffer | NodeJS.ArrayBufferView;

export type CompressCallback = (error: Error | null, result: Buffer) => void;

export interface BrotliOptions extends TransformOptions {
  /** Operation for each written chunk (streams). Default BROTLI_OPERATION_PROCESS. */
  flush?: number;
  /** Operation at the end of the input (streams). Default BROTLI_OPERATION_FINISH. */
  finishFlush?: number;
  /** Output granularity of streams, >= 64. Default 16384. */
  chunkSize?: number;
  /** Map of BROTLI_PARAM_* / BROTLI_DECODER_PARAM_* keys to values. */
  params?: { [key: number]: number | boolean };
  /** One-shot calls fail with ERR_BUFFER_TOO_LARGE above this size. */
  maxOutputLength?: number;
}

export interface BrotliStream extends Transform {
  /** Input bytes written so far. */
  readonly bytesWritten: number;
  flush(kind?: number, callback?: () => void): void;
  flush(callback?: () => void): void;
  close(callback?: () => void): void;
}

export class BrotliCompress extends Transform implements BrotliStream {
  constructor(options?: BrotliOptions);
  readonly bytesWritten: number;
  flush(kind?: number, callback?: () => void): void;
  flush(callback?: () => void): void;
  close(callback?: () => void): void;
}

export class BrotliDecompress extends Transform implements BrotliStream {
  constructor(options?: BrotliOptions);
  readonly bytesWritten: number;
  flush(kind?: number, callback?: () => void): void;
  flush(callback?: () => void): void;
  close(callback?: () => void): void;
}

export function brotliCompressSync(buffer: InputType, options?: BrotliOptions): Buffer;
export function brotliDecompressSync(buffer: InputType, options?: BrotliOptions): Buffer;

export function brotliCompress(buffer: InputType, options: BrotliOptions, callback: CompressCallback): void;
export function brotliCompress(buffer: InputType, callback: CompressCallback): void;
export function brotliDecompress(buffer: InputType, options: BrotliOptions, callback: CompressCallback): void;
export function brotliDecompress(buffer: InputType, callback: CompressCallback): void;

export function brotliCompressAsync(buffer: InputType, options?: BrotliOptions): Promise<Buffer>;
export function brotliDecompressAsync(buffer: InputType, options?: BrotliOptions): Promise<Buffer>;

export function createBrotliCompress(options?: BrotliOptions): BrotliCompress;
export function createBrotliDecompress(options?: BrotliOptions): BrotliDecompress;

/** Every BROTLI_* key of zlib.constants (same values) plus newer encoder parameters (BROTLI_PARAM_STREAM_OFFSET and up). */
export const constants: { readonly [name: string]: number } & {
  readonly BROTLI_OPERATION_PROCESS: number;
  readonly BROTLI_OPERATION_FLUSH: number;
  readonly BROTLI_OPERATION_FINISH: number;
  readonly BROTLI_OPERATION_EMIT_METADATA: number;
  readonly BROTLI_PARAM_MODE: number;
  readonly BROTLI_MODE_GENERIC: number;
  readonly BROTLI_MODE_TEXT: number;
  readonly BROTLI_MODE_FONT: number;
  readonly BROTLI_PARAM_QUALITY: number;
  readonly BROTLI_MIN_QUALITY: number;
  readonly BROTLI_MAX_QUALITY: number;
  readonly BROTLI_DEFAULT_QUALITY: number;
  readonly BROTLI_PARAM_LGWIN: number;
  readonly BROTLI_PARAM_LGBLOCK: number;
  readonly BROTLI_PARAM_SIZE_HINT: number;
  readonly BROTLI_PARAM_LARGE_WINDOW: number;
  /**
   * abrotli-specific: quality 10 seeded search. On (1) by default in this
   * package; pass 0 in `params` to opt out (output then matches the C
   * library's default).
   */
  readonly BROTLI_PARAM_Q10_SEEDED_SEARCH: number;
  readonly BROTLI_DECODER_PARAM_LARGE_WINDOW: number;
};

/** The addon variant in use. */
export const isa: 'avx2' | 'avx512';
/** abrotli library version, e.g. "1.2.0". */
export const version: string;
export const cpuFeatures: Readonly<{
  x64: boolean;
  avx2: boolean;
  bmi1: boolean;
  bmi2: boolean;
  osYmm: boolean;
  avx512f: boolean;
  avx512bw: boolean;
  avx512vl: boolean;
  avx512dq: boolean;
  avx512vbmi: boolean;
  osZmm: boolean;
}>;

declare const abrotli: {
  brotliCompressSync: typeof brotliCompressSync;
  brotliDecompressSync: typeof brotliDecompressSync;
  brotliCompress: typeof brotliCompress;
  brotliDecompress: typeof brotliDecompress;
  brotliCompressAsync: typeof brotliCompressAsync;
  brotliDecompressAsync: typeof brotliDecompressAsync;
  createBrotliCompress: typeof createBrotliCompress;
  createBrotliDecompress: typeof createBrotliDecompress;
  BrotliCompress: typeof BrotliCompress;
  BrotliDecompress: typeof BrotliDecompress;
  constants: typeof constants;
  isa: typeof isa;
  version: typeof version;
  cpuFeatures: typeof cpuFeatures;
};
export default abrotli;
