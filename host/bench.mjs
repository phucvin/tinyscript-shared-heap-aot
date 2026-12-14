import { performance } from "node:perf_hooks";
import { SharedRealmHost } from "./shared-realm-host.mjs";

const BUILD_DIR = process.argv[2] ?? "build";
const RT_WASM = `${BUILD_DIR}/tinyscript-runtime-core.wasm`;
const FIB_N = Number(process.argv[3] ?? 40);
const LOOP_ITERS = Number(process.argv[4] ?? 100_000);

function jsFib(n) {
  if (n <= 1) return n;
  return jsFib(n - 1) + jsFib(n - 2);
}

function fmtMs(ms) {
  return `${ms.toFixed(2)} ms`;
}

async function main() {
  console.log(`=== Shared-Realm AOT Benchmark (fib(${FIB_N}), cross-call loop=${LOOP_ITERS.toLocaleString()}) ===\n`);

  // 1. Setup runtime + primary + lazy modules
  const tRt0 = performance.now();
  const host = await SharedRealmHost.create(RT_WASM);
  const rtInitMs = performance.now() - tRt0;

  const tPrim0 = performance.now();
  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);
  const primMs = performance.now() - tPrim0;

  const lib01 = await host.loadLazyModule(`${BUILD_DIR}/mods/lib01.wasm`);
  const app01 = await host.loadLazyModule(`${BUILD_DIR}/mods/app01.wasm`);

  console.log("1. Startup & Lazy Load Latency:");
  console.log(`   runtime-core.wasm compile+instantiate : ${fmtMs(rtInitMs)}`);
  console.log(`   primary app.wasm open+bind            : ${fmtMs(primMs)}`);
  console.log(`   lazy lib01.wasm (base=0x${lib01.literalBase.toString(16)}, ${lib01.bytes} B) : ${fmtMs(lib01.loadMs)}`);
  console.log(`   lazy app01.wasm (base=0x${app01.literalBase.toString(16)}, ${app01.bytes} B) : ${fmtMs(app01.loadMs)}`);

  // Warmup small fib so V8/TurboFan/Liftoff tiers settle
  host.callRaw(lib01.modId, "fib", 20);
  host.callRaw(app01.modId, "benchFibFromLib", 20);
  jsFib(20);

  // 2. fib(N) directly in lib01.wasm
  const tLib0 = performance.now();
  const libFibRaw = host.callRaw(lib01.modId, "fib", FIB_N);
  const libFibMs = performance.now() - tLib0;
  const libFib = host.decodeBoxedResult(lib01.modId, "fib", libFibRaw);

  // 3. fib(N) called from app01.wasm via ES import from lib01.wasm
  const tApp0 = performance.now();
  const appFibRaw = host.callRaw(app01.modId, "benchFibFromLib", FIB_N);
  const appFibMs = performance.now() - tApp0;
  const appFib = host.decodeBoxedResult(app01.modId, "benchFibFromLib", appFibRaw);

  // 4. Native Node.js V8 JS baseline
  const tJs0 = performance.now();
  const v8Fib = jsFib(FIB_N);
  const v8FibMs = performance.now() - tJs0;

  console.log(`\n2. Compute Benchmark — fib(${FIB_N}) (expected ${v8Fib}):`);
  console.log(`   lib01.wasm direct fib(${FIB_N})            : ${fmtMs(libFibMs)}  (result=${libFib})`);
  console.log(`   app01.wasm -> ES import lib01.fib(${FIB_N}) : ${fmtMs(appFibMs)}  (result=${appFib}, overhead=${(appFibMs - libFibMs).toFixed(2)} ms)`);
  console.log(`   Node.js V8 native JS fib(${FIB_N})          : ${fmtMs(v8FibMs)}  (result=${v8Fib}, AOT/V8 ratio=${(libFibMs / v8FibMs).toFixed(2)}x)`);

  if (libFib !== v8Fib || appFib !== v8Fib) {
    throw new Error(`fib(${FIB_N}) mismatch: lib=${libFib}, app=${appFib}, v8=${v8Fib}`);
  }

  // 5. Cross-module call boundary overhead: localAdd vs imported lib01.fastAdd
  host.callRaw(app01.modId, "benchLocalAddLoop", 1000);
  host.callRaw(app01.modId, "benchCrossAddLoop", 1000);

  const tLoc0 = performance.now();
  const locRaw = host.callRaw(app01.modId, "benchLocalAddLoop", LOOP_ITERS);
  const locMs = performance.now() - tLoc0;
  const locRes = host.decodeBoxedResult(app01.modId, "benchLocalAddLoop", locRaw);

  const tCross0 = performance.now();
  const crossRaw = host.callRaw(app01.modId, "benchCrossAddLoop", LOOP_ITERS);
  const crossMs = performance.now() - tCross0;
  const crossRes = host.decodeBoxedResult(app01.modId, "benchCrossAddLoop", crossRaw);

  const locNs = (locMs * 1e6) / LOOP_ITERS;
  const crossNs = (crossMs * 1e6) / LOOP_ITERS;

  console.log(`\n3. Call Boundary Overhead (${LOOP_ITERS.toLocaleString()} calls):`);
  console.log(`   app01 localAdd(acc, 1)                : ${fmtMs(locMs)}  (${locNs.toFixed(1)} ns/call, result=${locRes})`);
  console.log(`   app01 -> lib01.fastAdd(acc, 1)        : ${fmtMs(crossMs)}  (${crossNs.toFixed(1)} ns/call, result=${crossRes})`);
  console.log(`   cross-module delta                    : +${(crossNs - locNs).toFixed(1)} ns/call`);
}

await main();
