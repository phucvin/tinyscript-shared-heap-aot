import { readFileSync } from "node:fs";
import { gzipSync } from "node:zlib";
import { performance } from "node:perf_hooks";
import { execFileSync } from "node:child_process";
import { SharedRealmHost } from "./shared-realm-host.mjs";

const BUILD_DIR = process.argv[2] ?? "build";
const RT_WASM = `${BUILD_DIR}/tinyscript-runtime-core.wasm`;
const MODE = process.argv[3] ?? "all";

/* ---------- Identical Push-Pull Hybrid Signals Implementation in Native JS (V8) ---------- */
function createV8Signals() {
  const STATE_CLEAN = 0;
  const STATE_CHECK = 1;
  const STATE_DIRTY = 2;

  let activeConsumer = null;
  let batchDepth = 0;
  let flushing = false;
  const pendingEffects = [];

  function sameValue(a, b) {
    return a === b || (a !== a && b !== b);
  }

  function track(source) {
    const consumer = activeConsumer;
    if (consumer === null) return;
    const deps = consumer.deps;
    for (let i = 0; i < deps.length; i++) {
      if (deps[i] === source) {
        consumer.depVersions[i] = source.version;
        return;
      }
    }
    deps.push(source);
    consumer.depVersions.push(source.version);
    source.subs.push(consumer);
  }

  function detachDeps(consumer) {
    const deps = consumer.deps;
    for (let i = 0; i < deps.length; i++) {
      const subs = deps[i].subs;
      const idx = subs.indexOf(consumer);
      if (idx !== -1) subs.splice(idx, 1);
    }
    consumer.deps = [];
    consumer.depVersions = [];
  }

  function flushEffects() {
    if (flushing || batchDepth > 0) return;
    flushing = true;
    try {
      while (pendingEffects.length > 0) {
        const eff = pendingEffects.shift();
        eff.queued = false;
        eff.runIfNecessary();
      }
    } finally {
      flushing = false;
    }
  }

  class Signal {
    constructor(initial) {
      this.version = 0;
      this.subs = [];
      this._value = initial;
    }
    updateIfNecessary() {}
    get() {
      track(this);
      return this._value;
    }
    peek() {
      return this._value;
    }
    set(next) {
      if (sameValue(this._value, next)) return;
      this._value = next;
      this.version++;
      const subs = this.subs.slice();
      for (let i = 0; i < subs.length; i++) {
        subs[i].mark(STATE_DIRTY);
      }
      if (batchDepth === 0) {
        flushEffects();
      }
    }
  }

  class Computed {
    constructor(fn) {
      this.version = 0;
      this.subs = [];
      this.state = STATE_DIRTY;
      this.deps = [];
      this.depVersions = [];
      this._fn = fn;
      this._value = undefined;
      this._hasValue = false;
    }
    mark(nextState) {
      if (this.state < nextState) {
        this.state = nextState;
        const subs = this.subs;
        for (let i = 0; i < subs.length; i++) {
          subs[i].mark(STATE_CHECK);
        }
      }
    }
    updateIfNecessary() {
      if (this.state === STATE_CLEAN) return;
      if (this.state === STATE_CHECK) {
        const deps = this.deps;
        const versions = this.depVersions;
        for (let i = 0; i < deps.length; i++) {
          const dep = deps[i];
          dep.updateIfNecessary();
          if (dep.version !== versions[i]) {
            this.state = STATE_DIRTY;
            break;
          }
        }
        if (this.state === STATE_CHECK) {
          this.state = STATE_CLEAN;
          return;
        }
      }
      detachDeps(this);
      const prev = activeConsumer;
      activeConsumer = this;
      let nextValue;
      try {
        nextValue = this._fn();
      } finally {
        activeConsumer = prev;
      }
      this.state = STATE_CLEAN;
      if (!this._hasValue || !sameValue(this._value, nextValue)) {
        this._value = nextValue;
        this._hasValue = true;
        this.version++;
      }
    }
    get() {
      this.updateIfNecessary();
      track(this);
      return this._value;
    }
    peek() {
      this.updateIfNecessary();
      return this._value;
    }
  }

  class EffectNode {
    constructor(fn) {
      this.state = STATE_DIRTY;
      this.deps = [];
      this.depVersions = [];
      this.queued = false;
      this.disposed = false;
      this._fn = fn;
      this._cleanup = null;
    }
    mark(nextState) {
      if (this.disposed) return;
      if (this.state < nextState) {
        this.state = nextState;
      }
      if (!this.queued) {
        this.queued = true;
        pendingEffects.push(this);
      }
    }
    runIfNecessary() {
      if (this.disposed || this.state === STATE_CLEAN) return;
      if (this.state === STATE_CHECK) {
        const deps = this.deps;
        const versions = this.depVersions;
        for (let i = 0; i < deps.length; i++) {
          const dep = deps[i];
          dep.updateIfNecessary();
          if (dep.version !== versions[i]) {
            this.state = STATE_DIRTY;
            break;
          }
        }
        if (this.state === STATE_CHECK) {
          this.state = STATE_CLEAN;
          return;
        }
      }
      if (this._cleanup !== null) {
        const cleanup = this._cleanup;
        this._cleanup = null;
        cleanup();
      }
      detachDeps(this);
      this.state = STATE_CLEAN;
      const prev = activeConsumer;
      activeConsumer = this;
      let ret;
      try {
        ret = this._fn();
      } finally {
        activeConsumer = prev;
      }
      if (typeof ret === "function") {
        this._cleanup = ret;
      }
    }
    dispose() {
      if (this.disposed) return;
      this.disposed = true;
      this.state = STATE_CLEAN;
      if (this._cleanup !== null) {
        const cleanup = this._cleanup;
        this._cleanup = null;
        cleanup();
      }
      detachDeps(this);
    }
  }

  const signal = (initial) => new Signal(initial);
  const computed = (fn) => new Computed(fn);
  const effect = (fn) => {
    const node = new EffectNode(fn);
    node.runIfNecessary();
    return () => node.dispose();
  };
  const batch = (fn) => {
    batchDepth++;
    try {
      return fn();
    } finally {
      batchDepth--;
      if (batchDepth === 0) flushEffects();
    }
  };

  return { signal, computed, effect, batch };
}

/* ---------- V8 Benchmark Kernels (identical to mods/bench_signals.ts) ---------- */
function v8Diamond(iters) {
  const { signal, computed, effect } = createV8Signals();
  const src = signal(0);
  const left = computed(() => src.get() * 2);
  const right = computed(() => src.get() + 5);
  const sum = computed(() => left.get() + right.get());
  let acc = 0;
  const dispose = effect(() => { acc += sum.get(); });
  for (let i = 1; i <= iters; i++) src.set(i);
  dispose();
  return acc;
}

function v8DeepChain(depth, iters) {
  const { signal, computed, effect } = createV8Signals();
  const src = signal(0);
  let cur = src;
  for (let d = 0; d < depth; d++) {
    const prev = cur;
    cur = computed(() => prev.get() + 1);
  }
  const leaf = cur;
  let acc = 0;
  const dispose = effect(() => { acc += leaf.get(); });
  for (let i = 1; i <= iters; i++) src.set(i);
  dispose();
  return acc;
}

function v8WideFanout(width, iters) {
  const { signal, computed, effect } = createV8Signals();
  const src = signal(0);
  const nodes = [];
  for (let w = 0; w < width; w++) {
    const offset = w + 1;
    nodes.push(computed(() => src.get() + offset));
  }
  let acc = 0;
  const dispose = effect(() => {
    let s = 0;
    for (let w = 0; w < nodes.length; w++) s += nodes[w].get();
    acc += s;
  });
  for (let i = 1; i <= iters; i++) src.set(i);
  dispose();
  return acc;
}

function v8EarlyCutoff(width, iters) {
  const { signal, computed, effect } = createV8Signals();
  const src = signal(0);
  const isEven = computed(() => (src.get() & 1) === 0);
  const downstream = [];
  for (let w = 0; w < width; w++) {
    const k = w + 1;
    downstream.push(computed(() => (isEven.get() ? k : -k)));
  }
  let effectRuns = 0;
  let lastSum = 0;
  const dispose = effect(() => {
    effectRuns++;
    let s = 0;
    for (let w = 0; w < downstream.length; w++) s += downstream[w].get();
    lastSum = s;
  });
  for (let i = 1; i <= iters; i++) src.set(i * 2);
  dispose();
  return effectRuns * 1000000 + lastSum;
}

function v8BatchedCart(iters) {
  const { signal, computed, effect, batch } = createV8Signals();
  const qty = signal(2);
  const price = signal(25);
  const coupon = signal(0);
  const gross = computed(() => qty.get() * price.get());
  const net = computed(() => {
    const v = gross.get() - coupon.get();
    return v > 0 ? v : 0;
  });
  const tier = computed(() => {
    const n = net.get();
    if (n >= 200) return 2;
    if (n >= 100) return 1;
    return 0;
  });
  let acc = 0;
  let tierChanges = 0;
  const d1 = effect(() => { acc += net.get(); });
  const d2 = effect(() => { tierChanges += tier.get() + 1; });
  for (let i = 1; i <= iters; i++) {
    const q = (i % 10) + 1;
    const p = 20 + (i % 5) * 5;
    const c = (i % 3) * 10;
    batch(() => {
      qty.set(q);
      price.set(p);
      coupon.set(c);
    });
  }
  d1();
  d2();
  return acc + tierChanges;
}

function v8CrossShapeCart(iters) {
  const { signal, computed, effect, batch } = createV8Signals();
  const qty = signal(2);
  const price = signal(25);
  const coupon = signal(0);
  const netLog = [];
  const tierLog = [];
  const gross = computed(() => qty.get() * price.get());
  const net = computed(() => {
    const v = gross.get() - coupon.get();
    return v > 0 ? v : 0;
  });
  const tier = computed(() => {
    const n = net.get();
    if (n >= 200) return "VIP";
    if (n >= 100) return "PLUS";
    return "STD";
  });
  const d1 = effect(() => { netLog.push(net.get()); });
  const d2 = effect(() => { tierLog.push(tier.get()); });
  for (let i = 1; i <= iters; i++) {
    const q = (i % 10) + 1;
    const p = 20 + (i % 5) * 5;
    const c = (i % 3) * 10;
    batch(() => {
      qty.set(q);
      price.set(p);
      coupon.set(c);
    });
  }
  d1();
  d2();
  return qty.peek() * price.peek() - coupon.peek();
}

/* ---------- Isolated Memory Subprocess Probes ---------- */
if (MODE === "mem-v8") {
  const count = Number(process.argv[4] ?? 0);
  global.gc?.();
  const before = process.memoryUsage();
  const { signal, computed, effect } = createV8Signals();
  let retained = [];
  let sum = 0;
  for (let i = 0; i < count; i++) {
    const s = signal(i);
    const c = computed(() => s.get() * 2 + 1);
    const d = effect(() => { sum += c.get(); });
    retained.push({ s, c, d });
  }
  global.gc?.();
  const afterAlloc = process.memoryUsage();
  for (let i = 0; i < retained.length; i++) retained[i].d();
  retained = [];
  global.gc?.();
  const afterFree = process.memoryUsage();
  console.log(JSON.stringify({
    count,
    sum,
    beforeHeap: before.heapUsed,
    afterAllocHeap: afterAlloc.heapUsed,
    afterFreeHeap: afterFree.heapUsed,
    beforeRss: before.rss,
    afterAllocRss: afterAlloc.rss,
    afterFreeRss: afterFree.rss,
  }));
  process.exit(0);
}

if (MODE === "mem-aot") {
  const count = Number(process.argv[4] ?? 0);
  global.gc?.();
  const beforeHost = process.memoryUsage();
  const host = await SharedRealmHost.create(RT_WASM);
  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);
  const bench = await host.loadLazyModule(`${BUILD_DIR}/mods/bench_signals.wasm`);
  host.rt.ta_wasm_host_gc();
  global.gc?.();
  const afterInit = process.memoryUsage();
  const wasmMemInit = host.rt.memory.buffer.byteLength;

  const sumRaw = host.callRaw(bench.modId, "allocLiveTriples", count);
  const sum = host.decodeBoxedResult(bench.modId, "allocLiveTriples", sumRaw);
  host.rt.ta_wasm_host_gc();
  global.gc?.();
  const afterAlloc = process.memoryUsage();
  const wasmMemAlloc = host.rt.memory.buffer.byteLength;

  host.callRaw(bench.modId, "clearLiveTriples");
  host.rt.ta_wasm_host_gc();
  global.gc?.();
  const afterFree = process.memoryUsage();
  const wasmMemFree = host.rt.memory.buffer.byteLength;

  console.log(JSON.stringify({
    count,
    sum,
    beforeRss: beforeHost.rss,
    afterInitRss: afterInit.rss,
    afterAllocRss: afterAlloc.rss,
    afterFreeRss: afterFree.rss,
    wasmMemInit,
    wasmMemAlloc,
    wasmMemFree,
  }));
  process.exit(0);
}

/* ---------- Main Benchmark Runner ---------- */
function median(arr) {
  const s = [...arr].sort((a, b) => a - b);
  return s[Math.floor(s.length / 2)];
}

function measure(fn, runs = 3) {
  const times = [];
  let res;
  for (let r = 0; r < runs; r++) {
    const t0 = performance.now();
    res = fn();
    times.push(performance.now() - t0);
  }
  return { ms: median(times), res };
}

function runSubprocessMem(mode, count) {
  const out = execFileSync(
    process.execPath,
    ["--expose-gc", process.argv[1], BUILD_DIR, mode, String(count)],
    { encoding: "utf8" },
  );
  return JSON.parse(out.trim());
}

async function main() {
  console.log("=== Push-Pull Hybrid Signals Benchmark: TinyScript Shared-Heap AOT vs Node.js V8 ===\n");

  // 1. Module sizes
  console.log("1. WASM Module Sizes (release/stripped):");
  for (const name of ["lib02.wasm", "app03.wasm", "app04.wasm", "bench_signals.wasm"]) {
    const bytes = readFileSync(`${BUILD_DIR}/mods/${name}`);
    const gz = gzipSync(bytes);
    console.log(`   ${name.padEnd(20)} raw=${String(bytes.length).padStart(7)} B   gzip=${String(gz.length).padStart(6)} B`);
  }

  // 2. Setup AOT host for in-module benchmarks
  const host = await SharedRealmHost.create(RT_WASM);
  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);
  const bench = await host.loadLazyModule(`${BUILD_DIR}/mods/bench_signals.wasm`);

  const callBench = (fn, ...args) =>
    host.decodeBoxedResult(bench.modId, fn, host.callRaw(bench.modId, fn, ...args));

  // Warmup
  callBench("benchDiamond", 200);
  callBench("benchDeepChain", 20, 100);
  callBench("benchWideFanout", 20, 100);
  callBench("benchEarlyCutoff", 10, 200);
  callBench("benchBatchedCart", 200);
  v8Diamond(200);
  v8DeepChain(20, 100);
  v8WideFanout(20, 100);
  v8EarlyCutoff(10, 200);
  v8BatchedCart(200);

  const cases = [
    {
      name: "Diamond DAG (5k writes)",
      ops: 5_000,
      aot: () => callBench("benchDiamond", 5_000),
      v8: () => v8Diamond(5_000),
    },
    {
      name: "Deep Chain (depth=50, 500 writes)",
      ops: 500,
      aot: () => callBench("benchDeepChain", 50, 500),
      v8: () => v8DeepChain(50, 500),
    },
    {
      name: "Wide Fan-out (width=100, 250 writes)",
      ops: 250,
      aot: () => callBench("benchWideFanout", 100, 250),
      v8: () => v8WideFanout(100, 250),
    },
    {
      name: "Early Cutoff (width=20, 5k writes)",
      ops: 5_000,
      aot: () => callBench("benchEarlyCutoff", 20, 5_000),
      v8: () => v8EarlyCutoff(20, 5_000),
    },
    {
      name: "Batched Cart (in-module, 2k batches)",
      ops: 2_000,
      aot: () => callBench("benchBatchedCart", 2_000),
      v8: () => v8BatchedCart(2_000),
    },
  ];

  console.log("\n2. Performance Benchmarks — In-Module TinyScript AOT vs Node.js V8 (median of 3):");
  const perfResults = [];
  for (const c of cases) {
    const rAot = measure(c.aot, 3);
    const rV8 = measure(c.v8, 3);
    if (rAot.res !== rV8.res) {
      throw new Error(`Mismatch on ${c.name}: AOT=${rAot.res} vs V8=${rV8.res}`);
    }
    const aotUs = (rAot.ms * 1000) / c.ops;
    const v8Us = (rV8.ms * 1000) / c.ops;
    const ratio = rAot.ms / rV8.ms;
    perfResults.push({ ...c, aotMs: rAot.ms, v8Ms: rV8.ms, aotUs, v8Us, ratio });
    console.log(
      `   ${c.name.padEnd(38)} AOT=${rAot.ms.toFixed(2).padStart(7)} ms (${aotUs.toFixed(2).padStart(6)} us/op)` +
      ` | V8=${rV8.ms.toFixed(2).padStart(6)} ms (${v8Us.toFixed(2).padStart(5)} us/op) | AOT/V8=${ratio.toFixed(2)}x`
    );
  }

  // 3. Cross-module reactive graph benchmark (app03 -> lib02 -> app04)
  const crossIters = 500;
  const hostCross = await SharedRealmHost.create(RT_WASM);
  await hostCross.openPrimary(`${BUILD_DIR}/mods/app.wasm`);
  await hostCross.loadLazyModule(`${BUILD_DIR}/mods/lib02.wasm`);
  const app03 = await hostCross.loadLazyModule(`${BUILD_DIR}/mods/app03.wasm`);
  const app04 = await hostCross.loadLazyModule(`${BUILD_DIR}/mods/app04.wasm`);
  hostCross.callRaw(app04.modId, "startTelemetry");

  // Warmup
  hostCross.callRaw(app03.modId, "benchCrossCartBatch", 100);
  v8CrossShapeCart(100);

  const rCrossAot = measure(() =>
    hostCross.decodeBoxedResult(app03.modId, "benchCrossCartBatch", hostCross.callRaw(app03.modId, "benchCrossCartBatch", crossIters)),
    3,
  );
  const rCrossV8 = measure(() => v8CrossShapeCart(crossIters), 3);
  if (rCrossAot.res !== rCrossV8.res) {
    throw new Error(`Mismatch on Cross-App Cart: AOT=${rCrossAot.res} vs V8=${rCrossV8.res}`);
  }
  const crossAotUs = (rCrossAot.ms * 1000) / crossIters;
  const crossV8Us = (rCrossV8.ms * 1000) / crossIters;
  console.log("\n3. Cross-App Reactive Graph (app03.wasm -> lib02.wasm -> app04.wasm, 500 batched 3-signal writes):");
  console.log(
    `   Cross-App Cart (app03->lib02->app04)   AOT=${rCrossAot.ms.toFixed(2).padStart(7)} ms (${crossAotUs.toFixed(2).padStart(6)} us/op)` +
    ` | V8=${rCrossV8.ms.toFixed(2).padStart(6)} ms (${crossV8Us.toFixed(2).padStart(5)} us/op) | AOT/V8=${(rCrossAot.ms / rCrossV8.ms).toFixed(2)}x`
  );

  // 4. Memory usage comparison (isolated subprocesses with --expose-gc)
  console.log("\n4. Memory Usage — Live Reactive Triples (signal + computed + effect) [isolated --expose-gc]:");
  for (const n of [1_000, 5_000, 10_000]) {
    const v8m = runSubprocessMem("mem-v8", n);
    const aotm = runSubprocessMem("mem-aot", n);
    if (v8m.sum !== aotm.sum) {
      throw new Error(`Memory probe sum mismatch for N=${n}: V8=${v8m.sum}, AOT=${aotm.sum}`);
    }
    const v8Delta = v8m.afterAllocHeap - v8m.beforeHeap;
    const v8PerTriple = v8Delta / n;
    const v8RetainedAfterFree = v8m.afterFreeHeap - v8m.beforeHeap;
    const aotWasmDelta = aotm.wasmMemAlloc - aotm.wasmMemInit;
    const aotPerTriple = aotWasmDelta / n;
    const aotRssDelta = aotm.afterAllocRss - aotm.afterInitRss;
    console.log(`   N = ${String(n).padStart(6)} triples:`);
    console.log(
      `     Node.js V8    : heapDelta=${(v8Delta / 1024).toFixed(1).padStart(8)} KiB (${v8PerTriple.toFixed(0).padStart(5)} B/triple), ` +
      `afterDispose=${(v8RetainedAfterFree / 1024).toFixed(1)} KiB, RSS=${(v8m.afterAllocRss / (1024 * 1024)).toFixed(1)} MiB`
    );
    console.log(
      `     TinyScript AOT: wasmMem=${(aotm.wasmMemInit / (1024 * 1024)).toFixed(2)}->${(aotm.wasmMemAlloc / (1024 * 1024)).toFixed(2)} MiB ` +
      `(delta=${(aotWasmDelta / 1024).toFixed(1).padStart(8)} KiB, ${aotPerTriple.toFixed(0).padStart(5)} B/triple), ` +
      `rssDelta=${(aotRssDelta / 1024).toFixed(1)} KiB, RSS=${(aotm.afterAllocRss / (1024 * 1024)).toFixed(1)} MiB`
    );
  }
}

await main();
