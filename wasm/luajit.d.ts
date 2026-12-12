export interface LuaJITOptions {
  /** URL of luajit_wasm.wasm (browser page or Web Worker). */
  wasmUrl?: string | URL;
  /** Raw WebAssembly bytes (Node.js, browser, or Web Worker). */
  wasmBinary?: Uint8Array | ArrayBuffer;
  /** Callback for stdout lines printed by Lua. */
  stdout?: (line: string) => void;
  /** Callback for stderr lines printed by Lua. */
  stderr?: (line: string) => void;
}

export interface MountFileOptions {
  /**
   * Take ownership of the Uint8Array without copying. The caller must not
   * mutate the buffer after mounting.
   */
  own?: boolean;
}

export type LuaArg = string | null | undefined;

export declare class LuaJITEngine {
  readonly FS: unknown;
  mkdir(path: string): void;
  mountFile(path: string, data: Uint8Array | string, options?: MountFileOptions): void;
  readFile(path: string): Uint8Array;
  chdir(path: string): void;
  doStringSync(code: string, name?: string): string | undefined;
  doString(code: string, name?: string): Promise<string | undefined>;
  callGlobal(name: string, ...args: LuaArg[]): string | undefined;
  getGlobal(name: string): (...args: LuaArg[]) => string | undefined;
  close(): void;
}

export declare function createLuaJIT(options?: LuaJITOptions): Promise<LuaJITEngine>;
export default createLuaJIT;
