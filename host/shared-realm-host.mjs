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

export class SharedRealmHost {
  constructor(rtInst) {
    this.rt = rtInst.exports;
    this.modules = [];
  }

  static async create(runtimeWasmPath, serviceFn = () => {}) {
    const rtMod = await WebAssembly.compile(readFileSync(runtimeWasmPath));
    const rtInst = await WebAssembly.instantiate(rtMod, {
      tinyscript_host: { service: serviceFn },
    });
    return new SharedRealmHost(rtInst);
  }

  async openPrimary(wasmPath) {
    const bytes = readFileSync(wasmPath);
    const rt = this.rt;
    const ptr = rt.ta_wasm_host_allocate(bytes.length);
    new Uint8Array(rt.memory.buffer, ptr, bytes.length).set(bytes);
    const st = rt.ta_wasm_host_open(ptr, bytes.length);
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
    this.modules[0] = { id: 0, exports: ex, module: mod };
    if (ex["tinyscript.start"]) this.callRaw(0, "tinyscript.start");
    return 0;
  }

  async loadLazyModule(wasmPath, literalBase) {
    const t0 = performance.now();
    const bytes = readFileSync(wasmPath);
    const rt = this.rt;
    const ptr = rt.ta_wasm_host_allocate(bytes.length);
    new Uint8Array(rt.memory.buffer, ptr, bytes.length).set(bytes);
    const modId = rt.ta_wasm_host_load_module(ptr, bytes.length, literalBase);
    if (modId < 0) throw new Error(`ta_wasm_host_load_module failed: ${STATUS[-modId] ?? -modId}`);

    const mod = await WebAssembly.compile(bytes);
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
    this.modules[modId] = { id: modId, exports: ex, module: mod };
    if (ex["tinyscript.start"]) this.callRaw(modId, "tinyscript.start");
    return { modId, bytes: bytes.length, loadMs: performance.now() - t0 };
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
}
