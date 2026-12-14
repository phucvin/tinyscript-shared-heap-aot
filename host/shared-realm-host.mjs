import { readFileSync } from "node:fs";
import { performance } from "node:perf_hooks";

export const STATUS = [
  "OK", "INVALID", "UNSUPPORTED", "LIMIT", "TRAP",
  "YIELD", "EFFECT", "DONE", "SUSPENDED", "THROWN", "NOTIFY", "WAITING",
];

function readLeb(buf, state) {
  let val = 0, shift = 0, b;
  do {
    b = buf[state.at++];
    val += (b & 127) * 2 ** shift;
    shift += 7;
  } while (b & 128);
  return val;
}

export function decodeCBOR(bytes) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  let at = 0;
  const len = (info) => {
    if (info < 24) return info;
    if (info === 24) return view.getUint8(at++);
    if (info === 25) { const v = view.getUint16(at); at += 2; return v; }
    if (info === 26) { const v = view.getUint32(at); at += 4; return v; }
    if (info === 27) { const v = view.getBigUint64(at); at += 8; return Number(v); }
    throw new Error(`CBOR len ${info}`);
  };
  const item = () => {
    const h = view.getUint8(at++), major = h >> 5, info = h & 31;
    if (major === 0) return len(info);
    if (major === 1) return -1 - len(info);
    if (major === 2) { const n = len(info); const b = bytes.subarray(at, at + n); at += n; return b; }
    if (major === 3) { const n = len(info); const s = new TextDecoder().decode(bytes.subarray(at, at + n)); at += n; return s; }
    if (major === 4) { const n = len(info); const a = []; for (let i = 0; i < n; i++) a.push(item()); return a; }
    if (major === 5) { const n = len(info); const o = {}; for (let i = 0; i < n; i++) { const k = item(); o[k] = item(); } return o; }
    if (major === 7) {
      if (info === 20) return false;
      if (info === 21) return true;
      if (info === 22) return null;
      if (info === 23) return undefined;
      if (info === 27) { const v = view.getFloat64(at); at += 8; return v; }
    }
    throw new Error(`CBOR head 0x${h.toString(16)}`);
  };
  return item();
}

export function encodeCBOR(value) {
  const out = [];
  const pushHead = (major, n) => {
    const m = major << 5;
    if (n < 24) {
      out.push(m | n);
    } else if (n < 0x100) {
      out.push(m | 24, n);
    } else if (n < 0x10000) {
      out.push(m | 25, (n >> 8) & 0xff, n & 0xff);
    } else {
      out.push(m | 26, (n >>> 24) & 0xff, (n >>> 16) & 0xff, (n >>> 8) & 0xff, n & 0xff);
    }
  };
  const write = (v) => {
    if (v === false) { out.push(0xf4); return; }
    if (v === true) { out.push(0xf5); return; }
    if (v === null) { out.push(0xf6); return; }
    if (v === undefined) { out.push(0xf7); return; }
    if (typeof v === "number") {
      if (Number.isInteger(v) && v >= 0 && v <= 0xffffffff) {
        pushHead(0, v);
      } else if (Number.isInteger(v) && v < 0 && -1 - v <= 0xffffffff) {
        pushHead(1, -1 - v);
      } else {
        out.push(0xfb);
        const buf = new ArrayBuffer(8);
        new DataView(buf).setFloat64(0, v, false);
        for (const b of new Uint8Array(buf)) out.push(b);
      }
      return;
    }
    if (typeof v === "string") {
      const b = new TextEncoder().encode(v);
      pushHead(3, b.length);
      for (const x of b) out.push(x);
      return;
    }
    if (v instanceof Uint8Array) {
      pushHead(2, v.length);
      for (const x of v) out.push(x);
      return;
    }
    if (Array.isArray(v)) {
      pushHead(4, v.length);
      for (const el of v) write(el);
      return;
    }
    if (typeof v === "object") {
      const keys = Object.keys(v);
      pushHead(5, keys.length);
      for (const k of keys) {
        write(k);
        write(v[k]);
      }
      return;
    }
    throw new Error(`Unsupported CBOR value: ${typeof v}`);
  };
  write(value);
  return new Uint8Array(out);
}

export class SharedRealmHost {
  constructor(rtInst, options = {}) {
    this.rt = rtInst.exports;
    this.modules = [];
    this.registry = options.registry ?? new Map();
    this.loadedByName = new Map();
    this.pendingAsync = [];
    this.customService = options.service ?? null;
  }

  static async create(runtimeWasmPath, optionsOrService = {}) {
    const options = typeof optionsOrService === "function"
      ? { service: optionsOrService }
      : optionsOrService;
    let hostRef = null;
    const rtMod = await WebAssembly.compile(readFileSync(runtimeWasmPath));
    const rtInst = await WebAssembly.instantiate(rtMod, {
      tinyscript_host: {
        service: (servicePtr) => {
          if (hostRef) hostRef._handleService(servicePtr);
        },
      },
    });
    hostRef = new SharedRealmHost(rtInst, options);
    return hostRef;
  }

  registerModule(name, wasmPath) {
    this.registry.set(name, wasmPath);
  }

  _handleService(servicePtr) {
    if (this.customService) {
      this.customService(servicePtr, this);
      return;
    }
    const rt = this.rt;
    const view = new DataView(rt.memory.buffer);
    const msgPtr = view.getUint32(servicePtr, true);
    const msgLen = view.getUint32(servicePtr + 4, true);
    const replyPtr = view.getUint32(servicePtr + 8, true);
    const replyCap = view.getUint32(servicePtr + 12, true);
    const frame = decodeCBOR(new Uint8Array(rt.memory.buffer, msgPtr, msgLen).slice());
    if (!Array.isArray(frame)) return;
    const [kind, ...rest] = frame;
    if (kind === 0) {
      // Synchronous request: [0, id, method, args]
      const [id, method, args] = rest;
      let replyFrame;
      try {
        const res = this._dispatchHostRequest(method, args ?? []);
        replyFrame = encodeCBOR([2, id, res]);
      } catch (err) {
        replyFrame = encodeCBOR([3, id, String(err?.message ?? err)]);
      }
      if (replyFrame.length > replyCap) throw new Error("Host reply exceeds capacity");
      new Uint8Array(rt.memory.buffer, replyPtr, replyFrame.length).set(replyFrame);
      new DataView(rt.memory.buffer).setUint32(servicePtr + 16, replyFrame.length, true);
    } else if (kind === 1) {
      // Async request: [1, id, method, args] -> queue for settlement after current call
      const [id, method, args] = rest;
      this.pendingAsync.push({ id, method, args: args ?? [] });
    }
  }

  _dispatchHostRequest(method, args) {
    if (method === "module.load") {
      const name = args[0];
      if (this.loadedByName.has(name)) {
        return this.loadedByName.get(name);
      }
      const wasmPath = this.registry.get(name);
      if (!wasmPath) throw new Error(`Unknown module: ${name}`);
      const info = this.loadLazyModuleSync(wasmPath, 0, { preserveActive: true });
      const meta = { modId: info.modId, literalBase: info.literalBase, bytes: info.bytes };
      this.loadedByName.set(name, meta);
      return meta;
    }
    if (method === "module.unload") {
      const name = args[0];
      const meta = this.loadedByName.get(name);
      if (!meta) return false;
      this.unloadModule(meta.modId);
      this.loadedByName.delete(name);
      return true;
    }
    throw new Error(`Unsupported host method: ${method}`);
  }

  async flushAsyncRequests() {
    while (this.pendingAsync.length > 0) {
      const req = this.pendingAsync.shift();
      let replyFrame;
      try {
        if (req.method === "module.load") {
          const name = req.args[0];
          let meta = this.loadedByName.get(name);
          if (!meta) {
            const wasmPath = this.registry.get(name);
            if (!wasmPath) throw new Error(`Unknown module: ${name}`);
            const info = await this.loadLazyModule(wasmPath, 0);
            meta = { modId: info.modId, literalBase: info.literalBase, bytes: info.bytes };
            this.loadedByName.set(name, meta);
          }
          replyFrame = encodeCBOR([2, req.id, meta]);
        } else {
          const res = this._dispatchHostRequest(req.method, req.args);
          replyFrame = encodeCBOR([2, req.id, res]);
        }
      } catch (err) {
        replyFrame = encodeCBOR([3, req.id, String(err?.message ?? err)]);
      }
      const rt = this.rt;
      const ptr = rt.ta_wasm_host_allocate(replyFrame.length);
      new Uint8Array(rt.memory.buffer, ptr, replyFrame.length).set(replyFrame);
      const st = rt.ta_wasm_host_reply(ptr, replyFrame.length);
      rt.ta_wasm_host_free(ptr, replyFrame.length);
      if (st !== 0) throw new Error(`ta_wasm_host_reply: ${STATUS[st] ?? st}`);
      rt.ta_wasm_host_drain();
    }
  }

  async openPrimary(wasmPath) {
    const bytes = readFileSync(wasmPath);
    const rt = this.rt;
    const ptr = rt.ta_wasm_host_allocate(bytes.length);
    new Uint8Array(rt.memory.buffer, ptr, bytes.length).set(bytes);
    const st = rt.ta_wasm_host_open(ptr, bytes.length);
    rt.ta_wasm_host_free(ptr, bytes.length);
    if (st !== 0) throw new Error(`ta_wasm_host_open: ${STATUS[st] ?? st}`);

    const mod = await WebAssembly.compile(bytes);
    const inst = await WebAssembly.instantiate(mod, { tinyscript: rt });
    const ex = inst.exports;

    const tbl = rt.__indirect_function_table;
    tbl.set(rt.ta_wasm_host_globals_slot(), ex["tinyscript.globals"]);
    if (ex["tinyscript.call"]) tbl.set(rt.ta_wasm_host_call_slot(), ex["tinyscript.call"]);
    this._wireInterpreted(mod, ex);

    const bst = rt.ta_wasm_host_bind();
    if (bst !== 0) throw new Error(`ta_wasm_host_bind: ${STATUS[bst] ?? bst}`);
    this.modules[0] = { id: 0, exports: ex, module: mod, literalBase: 0 };
    if (ex["tinyscript.start"]) this.callRaw(0, "tinyscript.start");
    return 0;
  }

  /**
   * Lazily load an AOT module into the shared realm/heap.
   * Pass literalBase = 0 (default) to auto-allocate and relocate literals in place.
   */
  async loadLazyModule(wasmPath, literalBase = 0) {
    const t0 = performance.now();
    const bytes = readFileSync(wasmPath);
    const rt = this.rt;
    const ptr = rt.ta_wasm_host_allocate(bytes.length);
    new Uint8Array(rt.memory.buffer, ptr, bytes.length).set(bytes);
    const modId = rt.ta_wasm_host_load_module(ptr, bytes.length, literalBase);
    if (modId < 0) {
      rt.ta_wasm_host_free(ptr, bytes.length);
      throw new Error(`ta_wasm_host_load_module failed: ${STATUS[-modId] ?? -modId}`);
    }
    const relocatedBytes = new Uint8Array(rt.memory.buffer, ptr, bytes.length).slice();
    rt.ta_wasm_host_free(ptr, bytes.length);
    const assignedBase = rt.ta_wasm_host_module_base(modId) >>> 0;

    const mod = await WebAssembly.compile(relocatedBytes);
    const inst = await WebAssembly.instantiate(mod, { tinyscript: rt });
    const ex = inst.exports;

    const tbl = rt.__indirect_function_table;
    tbl.set(rt.ta_wasm_host_globals_slot(), ex["tinyscript.globals"]);
    if (ex["tinyscript.call"]) {
      tbl.set(rt.ta_wasm_host_call_slot_for(modId), ex["tinyscript.call"]);
    }
    this._wireInterpreted(mod, ex);

    const bst = rt.ta_wasm_host_bind_module(modId);
    if (bst !== 0) throw new Error(`ta_wasm_host_bind_module(${modId}): ${STATUS[bst] ?? bst}`);
    this.modules[modId] = { id: modId, exports: ex, module: mod, literalBase: assignedBase };
    if (ex["tinyscript.start"]) this.callRaw(modId, "tinyscript.start");
    return { modId, literalBase: assignedBase, bytes: bytes.length, loadMs: performance.now() - t0 };
  }

  /**
   * Synchronous lazy load (usable inside tinyscript_host.service for guest-initiated request("module.load", [name])).
   * Note: when preserveActive=true (nested inside a host request), tinyscript.start is deferred until after
   * the runtime's current frame settles, or run directly if the module's start needs no host-frame reset.
   */
  loadLazyModuleSync(wasmPath, literalBase = 0, options = {}) {
    const t0 = performance.now();
    const bytes = readFileSync(wasmPath);
    const rt = this.rt;
    const ptr = rt.ta_wasm_host_allocate(bytes.length);
    new Uint8Array(rt.memory.buffer, ptr, bytes.length).set(bytes);
    const modId = rt.ta_wasm_host_load_module(ptr, bytes.length, literalBase);
    if (modId < 0) {
      rt.ta_wasm_host_free(ptr, bytes.length);
      throw new Error(`ta_wasm_host_load_module failed: ${STATUS[-modId] ?? -modId}`);
    }
    const relocatedBytes = new Uint8Array(rt.memory.buffer, ptr, bytes.length).slice();
    rt.ta_wasm_host_free(ptr, bytes.length);
    const assignedBase = rt.ta_wasm_host_module_base(modId) >>> 0;

    const mod = new WebAssembly.Module(relocatedBytes);
    const inst = new WebAssembly.Instance(mod, { tinyscript: rt });
    const ex = inst.exports;

    const tbl = rt.__indirect_function_table;
    tbl.set(rt.ta_wasm_host_globals_slot(), ex["tinyscript.globals"]);
    if (ex["tinyscript.call"]) {
      tbl.set(rt.ta_wasm_host_call_slot_for(modId), ex["tinyscript.call"]);
    }
    this._wireInterpreted(mod, ex);

    const bst = rt.ta_wasm_host_bind_module(modId);
    if (bst !== 0) throw new Error(`ta_wasm_host_bind_module(${modId}): ${STATUS[bst] ?? bst}`);
    this.modules[modId] = { id: modId, exports: ex, module: mod, literalBase: assignedBase };
    if (ex["tinyscript.start"]) {
      if (options.preserveActive) {
        const nst = rt.ta_wasm_host_begin_nested(modId);
        if (nst !== 0) throw new Error(`ta_wasm_host_begin_nested(${modId}): ${STATUS[nst] ?? nst}`);
        try {
          ex["tinyscript.start"]();
        } finally {
          rt.ta_wasm_host_end_nested();
        }
      } else {
        this.callRaw(modId, "tinyscript.start");
      }
    }
    return { modId, literalBase: assignedBase, bytes: bytes.length, loadMs: performance.now() - t0 };
  }

  unloadModule(modId) {
    const rt = this.rt;
    const st = rt.ta_wasm_host_unload_module(modId);
    if (st !== 0) throw new Error(`ta_wasm_host_unload_module(${modId}): ${STATUS[st] ?? st}`);
    this.modules[modId] = null;
  }

  pin(bits) {
    const id = this.rt.ta_wasm_host_pin(bits);
    if (id < 0) throw new Error("ta_wasm_host_pin: pin table full");
    return id;
  }

  unpin(pinId) {
    this.rt.ta_wasm_host_unpin(pinId);
  }

  _wireInterpreted(mod, ex) {
    for (const sec of WebAssembly.Module.customSections(mod, "tinyscript.interpreted")) {
      const buf = new Uint8Array(sec);
      const state = { at: 1 };
      for (let n = readLeb(buf, state); n > 0; n--) {
        const width = readLeb(buf, state);
        const slot = readLeb(buf, state);
        ex["tinyscript.table"].set(slot, this.rt[`run_interpreted/${width}`]);
      }
    }
  }

  callRaw(modId, exportName, ...args) {
    const rt = this.rt;
    const ex = this.modules[modId].exports;
    rt.ta_wasm_host_enter_module(modId);
    try {
      const res = ex[exportName](...args);
      if (typeof res === "bigint") rt.ta_wasm_host_keep(res);
      rt.ta_wasm_host_drain();
      return res;
    } catch (err) {
      if (err instanceof WebAssembly.RuntimeError) {
        const st = rt.ta_wasm_host_status();
        const rlen = rt.ta_wasm_host_reason_length();
        const rtxt = rlen ? new TextDecoder().decode(new Uint8Array(rt.memory.buffer, rt.ta_wasm_host_reason(), rlen)) : "";
        err.message += ` [runtime status=${STATUS[st] ?? st} reason="${rtxt}"]`;
      }
      throw err;
    }
  }

  boxExportResult(modId, exportName, rawVal) {
    if (typeof rawVal === "bigint") return rawVal;
    const rt = this.rt;
    const nameBytes = new TextEncoder().encode(exportName);
    const nptr = rt.ta_wasm_host_allocate(nameBytes.length);
    new Uint8Array(rt.memory.buffer, nptr, nameBytes.length).set(nameBytes);
    rt.ta_wasm_host_enter_module(modId);
    const kind = rt.ta_wasm_host_export_result(nptr, nameBytes.length);
    rt.ta_wasm_host_free(nptr, nameBytes.length);
    return rt.ta_wasm_host_box(kind, Number(rawVal));
  }

  decodeBoxedResult(modId, exportName, rawVal) {
    const rt = this.rt;
    const bits = this.boxExportResult(modId, exportName, rawVal);
    const st = rt.ta_wasm_host_result(bits);
    if (st !== 0) throw new Error(`ta_wasm_host_result: ${STATUS[st] ?? st}`);
    const outPtr = rt.ta_wasm_host_result_bytes();
    const outLen = rt.ta_wasm_host_result_length();
    return decodeCBOR(new Uint8Array(rt.memory.buffer, outPtr, outLen).slice());
  }

  awaitPromise(promiseBits) {
    const rt = this.rt;
    const state = rt.ta_wasm_host_settled(promiseBits);
    if (state === 0) throw new Error("Promise is still pending");
    if (state === 3) throw new Error("Value is not a Promise");
    const valBits = rt.ta_wasm_host_settled_value();
    const st = rt.ta_wasm_host_result(valBits);
    if (st !== 0) throw new Error(`ta_wasm_host_result(settled): ${STATUS[st] ?? st}`);
    const outPtr = rt.ta_wasm_host_result_bytes();
    const outLen = rt.ta_wasm_host_result_length();
    const decoded = decodeCBOR(new Uint8Array(rt.memory.buffer, outPtr, outLen).slice());
    if (state === 2) throw new Error(`Promise rejected: ${JSON.stringify(decoded)}`);
    return decoded;
  }
}
