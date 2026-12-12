// luajit.js — minimal typed ES module API for LuaJIT WebAssembly.
// Runs in Node.js, browser pages, and Web Workers under strict MV3 CSP.

import createLuaJITModule from "./luajit_wasm.js";

const encoder = new TextEncoder();
const decoder = new TextDecoder("utf-8");

function readBytes(mod, ptr, len) {
  if (!ptr || len === 0) return "";
  return decoder.decode(mod.HEAPU8.subarray(ptr, ptr + len));
}

function allocUtf8(mod, str) {
  const bytes = encoder.encode(str);
  const ptr = mod._malloc(bytes.length + 1);
  if (!ptr) throw new Error("Out of WebAssembly memory");
  mod.HEAPU8.set(bytes, ptr);
  mod.HEAPU8[ptr + bytes.length] = 0;
  return { ptr, len: bytes.length };
}

function ensureDir(FS, dirs, dirPath) {
  if (!dirPath || dirPath === "/" || dirs.has(dirPath)) return;
  const parts = dirPath.split("/").filter(Boolean);
  let cur = "";
  for (const part of parts) {
    cur += "/" + part;
    if (dirs.has(cur)) continue;
    try {
      FS.mkdir(cur);
    } catch (e) {
      // Directory already exists.
    }
    dirs.add(cur);
  }
}

export class LuaJITEngine {
  #mod;
  #L;
  #dirs = new Set(["/"]);
  #closed = false;

  constructor(mod, L) {
    this.#mod = mod;
    this.#L = L;
  }

  #assertOpen() {
    if (this.#closed) throw new Error("LuaJIT engine is closed");
  }

  /** Underlying Emscripten MEMFS object, if direct access is needed. */
  get FS() {
    this.#assertOpen();
    return this.#mod.FS;
  }

  /** Create a directory and all missing parent directories in the virtual FS. */
  mkdir(path) {
    this.#assertOpen();
    ensureDir(this.#mod.FS, this.#dirs, path);
  }

  /**
   * Mount a file (Uint8Array or UTF-8 string) into the virtual FS.
   * Pass `{ own: true }` to transfer ownership of a Uint8Array without copying.
   */
  mountFile(path, data, options) {
    this.#assertOpen();
    const FS = this.#mod.FS;
    const norm = path.startsWith("/") ? path : "/" + path;
    const slash = norm.lastIndexOf("/");
    const parent = slash > 0 ? norm.slice(0, slash) : "/";
    const base = norm.slice(slash + 1);
    if (slash > 0) ensureDir(FS, this.#dirs, parent);
    const isStr = typeof data === "string";
    const bytes = isStr ? encoder.encode(data) : data;
    const canOwn = isStr || Boolean(options?.own);
    if (canOwn && typeof FS.createDataFile === "function") {
      try {
        FS.unlink(norm);
      } catch (e) {
        // File did not exist yet.
      }
      FS.createDataFile(parent, base, bytes, true, true, true);
    } else {
      FS.writeFile(norm, bytes);
    }
  }

  /** Read a file from the virtual FS as bytes. */
  readFile(path) {
    this.#assertOpen();
    return this.#mod.FS.readFile(path);
  }

  /** Change the current working directory in the virtual FS. */
  chdir(path) {
    this.#assertOpen();
    const { ptr } = allocUtf8(this.#mod, path);
    try {
      const rc = this.#mod._ljw_chdir(ptr);
      if (rc !== 0) throw new Error(`chdir('${path}') failed`);
    } finally {
      this.#mod._free(ptr);
    }
  }

  /** Run a string of Lua code synchronously. Returns string result or undefined. */
  doStringSync(code, name = "=chunk") {
    this.#assertOpen();
    const mod = this.#mod;
    const cBuf = allocUtf8(mod, code);
    const nBuf = allocUtf8(mod, name);
    try {
      const status = mod._ljw_dostring(this.#L, cBuf.ptr, cBuf.len, nBuf.ptr);
      if (status !== 0) {
        const msg = readBytes(mod, mod._ljw_error_ptr(), mod._ljw_error_len());
        throw new Error(msg || `Lua error (code ${status})`);
      }
      if (!mod._ljw_has_result()) return undefined;
      return readBytes(mod, mod._ljw_result_ptr(), mod._ljw_result_len());
    } finally {
      mod._ljw_clear_buffers();
      mod._free(cBuf.ptr);
      mod._free(nBuf.ptr);
    }
  }

  /** Run a string of Lua code (async wrapper). */
  async doString(code, name = "=chunk") {
    return this.doStringSync(code, name);
  }

  /** Call a global Lua function with string (or null/undefined -> nil) arguments. */
  callGlobal(name, ...args) {
    this.#assertOpen();
    const mod = this.#mod;
    const nameBuf = allocUtf8(mod, name);
    const nargs = args.length;
    const argPtrsPtr = nargs > 0 ? mod._malloc(nargs * 4) : 0;
    const argLensPtr = nargs > 0 ? mod._malloc(nargs * 4) : 0;
    const allocated = [];

    try {
      for (let i = 0; i < nargs; i++) {
        const arg = args[i];
        if (arg === null || arg === undefined) {
          mod.HEAPU32[(argPtrsPtr >> 2) + i] = 0;
          mod.HEAPU32[(argLensPtr >> 2) + i] = 0;
        } else {
          const b = allocUtf8(mod, String(arg));
          allocated.push(b.ptr);
          mod.HEAPU32[(argPtrsPtr >> 2) + i] = b.ptr;
          mod.HEAPU32[(argLensPtr >> 2) + i] = b.len;
        }
      }
      const status = mod._ljw_call_global(this.#L, nameBuf.ptr, nargs, argPtrsPtr, argLensPtr);
      if (status !== 0) {
        const msg = readBytes(mod, mod._ljw_error_ptr(), mod._ljw_error_len());
        throw new Error(msg || `Lua error calling '${name}' (code ${status})`);
      }
      if (!mod._ljw_has_result()) return undefined;
      return readBytes(mod, mod._ljw_result_ptr(), mod._ljw_result_len());
    } finally {
      mod._ljw_clear_buffers();
      for (const p of allocated) mod._free(p);
      if (argPtrsPtr) mod._free(argPtrsPtr);
      if (argLensPtr) mod._free(argLensPtr);
      mod._free(nameBuf.ptr);
    }
  }

  /** Return a callable JS wrapper for a global Lua function. */
  getGlobal(name) {
    this.#assertOpen();
    return (...args) => this.callGlobal(name, ...args);
  }

  /** Close the Lua state and release its memory. */
  close() {
    if (this.#closed) return;
    this.#closed = true;
    this.#mod._ljw_close(this.#L);
    this.#L = 0;
    this.#mod = null;
    this.#dirs.clear();
  }
}

/**
 * Create a LuaJIT WebAssembly engine from a .wasm URL or raw bytes.
 * @param {object} [options]
 * @param {string|URL} [options.wasmUrl]
 * @param {Uint8Array|ArrayBuffer} [options.wasmBinary]
 * @param {(text: string) => void} [options.stdout]
 * @param {(text: string) => void} [options.stderr]
 * @returns {Promise<LuaJITEngine>}
 */
export async function createLuaJIT(options = {}) {
  const modOpts = {};
  if (options.wasmBinary) {
    modOpts.wasmBinary = options.wasmBinary instanceof Uint8Array
      ? options.wasmBinary
      : new Uint8Array(options.wasmBinary);
  }
  if (options.wasmUrl) {
    const urlStr = String(options.wasmUrl);
    modOpts.locateFile = (file) => (file.endsWith(".wasm") ? urlStr : file);
  }
  if (options.stdout) modOpts.print = options.stdout;
  if (options.stderr) modOpts.printErr = options.stderr;

  const mod = await createLuaJITModule(modOpts);
  const L = mod._ljw_new();
  if (!L) throw new Error("Failed to initialize LuaJIT state");
  return new LuaJITEngine(mod, L);
}

export default createLuaJIT;
