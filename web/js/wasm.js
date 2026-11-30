// Loads the TickMap core (C++ compiled to standalone WebAssembly) and the hand-written
// kernel module. Works in windows, workers and Node (pass bytes instead of a URL).

const compiled = new Map();

async function bytesOf(source) {
  if (source instanceof ArrayBuffer || ArrayBuffer.isView(source)) return source;
  const res = await fetch(source);
  if (!res.ok) throw new Error(`cannot load ${source}: ${res.status}`);
  return res.arrayBuffer();
}

async function compile(source) {
  const key = typeof source === 'string' ? source : null;
  if (key && compiled.has(key)) return compiled.get(key);
  const p = bytesOf(source).then((b) => WebAssembly.compile(b));
  if (key) compiled.set(key, p);
  return p;
}

// Every import the standalone module may ask for gets a harmless stub; the core does no IO.
function stubImports(module, overrides) {
  const imports = {};
  for (const imp of WebAssembly.Module.imports(module)) {
    imports[imp.module] ??= {};
    if (imp.kind !== 'function') continue;
    imports[imp.module][imp.name] = overrides[imp.name] ?? (() => 0);
  }
  return imports;
}

export class Core {
  static async load(coreSource, kernelSource) {
    const module = await compile(coreSource);
    let core;
    const instance = await WebAssembly.instantiate(
      module,
      stubImports(module, {
        emscripten_notify_memory_growth: () => {},
        proc_exit: (code) => { throw new Error(`wasm exit ${code}`); },
      }),
    );
    core = new Core(instance);
    if (kernelSource) {
      const km = await compile(kernelSource);
      const ki = await WebAssembly.instantiate(km, { env: { memory: instance.exports.memory } });
      core.kernels = ki.exports;
    }
    return core;
  }

  constructor(instance) {
    this.x = instance.exports;
    this.memory = this.x.memory;
    this.x._initialize?.();
    this.sizes = {
      pageEntry: this.x.tm_sizeof(0),
      stockInfo: this.x.tm_sizeof(1),
      stockStats: this.x.tm_sizeof(2),
      level: this.x.tm_sizeof(3),
      order: this.x.tm_sizeof(4),
      record: this.x.tm_sizeof(5),
      page: this.x.tm_sizeof(6),
    };
    this.simd = this.x.tm_has_simd() === 1;
  }

  // Views are re-created on every call: memory growth detaches old ones.
  get buffer() { return this.memory.buffer; }
  u8(ptr, len) { return new Uint8Array(this.memory.buffer, ptr, len); }
  view(Type, ptr, bytes) { return new Type(this.memory.buffer, ptr, bytes / Type.BYTES_PER_ELEMENT); }
  dv(ptr, bytes) { return new DataView(this.memory.buffer, ptr, bytes); }

  // Calls an exported function returning (ptr) with the byte length in tm_out_len().
  out(fn, ...args) {
    const ptr = this.x[fn](...args);
    return { ptr, len: this.x.tm_out_len() };
  }
  copy(Type, fn, ...args) {
    const { ptr, len } = this.out(fn, ...args);
    return len ? this.view(Type, ptr, len).slice() : new Type(0);
  }

  alloc(n) {
    const p = this.x.tm_alloc(n);
    if (!p) throw new Error(`wasm out of memory allocating ${n} bytes`);
    return p;
  }
  free(p) { if (p) this.x.tm_dealloc(p); }

  // Copies bytes into a reusable scratch buffer inside wasm memory; returns its address.
  scratch(name, bytes) {
    this._scratch ??= {};
    let s = this._scratch[name];
    if (!s || s.cap < bytes.byteLength) {
      if (s) this.free(s.ptr);
      const cap = Math.max(bytes.byteLength, 1 << 20);
      s = this._scratch[name] = { ptr: this.alloc(cap), cap };
    }
    this.u8(s.ptr, bytes.byteLength).set(bytes);
    return s.ptr;
  }
}
