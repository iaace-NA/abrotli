import type { BrotliOptions, InputType } from './index';

export function brotliCompress(buffer: InputType, options?: BrotliOptions): Promise<Buffer>;
export function brotliDecompress(buffer: InputType, options?: BrotliOptions): Promise<Buffer>;
