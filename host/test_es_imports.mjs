import assert from "node:assert/strict";
import { SharedRealmHost } from "./shared-realm-host.mjs";

const BUILD_DIR = process.argv[2] ?? "build";
const RT_WASM = `${BUILD_DIR}/tinyscript-runtime-core.wasm`;

async function runPreloadScenario(stressInterval) {
  console.log(`\n=== ES Import Test: Preload lib01 -> load app01 & app02 (GC stress=${stressInterval}) ===`);
  const host = await SharedRealmHost.create(RT_WASM);
  if (stressInterval > 0) host.rt.ta_wasm_host_stress(stressInterval);

  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);

  // 1. Load lib01 once into the shared realm
  const lib01 = await host.loadLazyModule(`${BUILD_DIR}/mods/lib01.wasm`);
  console.log(`  Loaded lib01 (id=${lib01.modId}, base=0x${lib01.literalBase.toString(16)}, ${lib01.bytes} B)`);

  // 2. Load app01 (uses `import { add, Counter, sharedLog, getCallCount } from "./lib01"`)
  const app01 = await host.loadLazyModule(`${BUILD_DIR}/mods/app01.wasm`);
  console.log(`  Loaded app01 (id=${app01.modId}, base=0x${app01.literalBase.toString(16)}, ${app01.bytes} B)`);

  const r1 = JSON.parse(host.decodeBoxedResult(app01.modId, "runApp01", host.callRaw(app01.modId, "runApp01")));
  assert.deepEqual(r1, {
    sum: 30,
    counter: 8,
    isInstance: true,
    calls: 1,
    log: ["app01:8"],
  });
  console.log("  [PASS] app01:", JSON.stringify(r1));

  // 3. Load app02 (uses `import * as lib01 from "./lib01"`) -> shares the EXACT SAME lib01 instance!
  const app02 = await host.loadLazyModule(`${BUILD_DIR}/mods/app02.wasm`);
  console.log(`  Loaded app02 (id=${app02.modId}, base=0x${app02.literalBase.toString(16)}, ${app02.bytes} B)`);

  const r2 = JSON.parse(host.decodeBoxedResult(app02.modId, "runApp02", host.callRaw(app02.modId, "runApp02")));
  assert.deepEqual(r2, {
    sum: 123,
    counter: 57,
    isInstance: true,
    calls: 2,
    log: ["app01:8", "app02:57"],
  });
  console.log("  [PASS] app02 (shared lib01 state):", JSON.stringify(r2));
}

async function runAutoLoadScenario(stressInterval) {
  console.log(`\n=== ES Import Test: Auto-load lib01 on demand from app01, reused by app02 (GC stress=${stressInterval}) ===`);
  const host = await SharedRealmHost.create(RT_WASM);
  if (stressInterval > 0) host.rt.ta_wasm_host_stress(stressInterval);

  host.registerModule("lib01", `${BUILD_DIR}/mods/lib01.wasm`);
  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);

  // Load app01 WITHOUT preloading lib01 -> app01's ES import stub auto-loads lib01 via tinyscript:host!
  const app01 = await host.loadLazyModule(`${BUILD_DIR}/mods/app01.wasm`);
  const r1 = JSON.parse(host.decodeBoxedResult(app01.modId, "runApp01", host.callRaw(app01.modId, "runApp01")));
  assert.deepEqual(r1, {
    sum: 30,
    counter: 8,
    isInstance: true,
    calls: 1,
    log: ["app01:8"],
  });
  console.log("  [PASS] app01 auto-loaded lib01:", JSON.stringify(r1));

  // Load app02 -> reuses the lib01 that app01 auto-loaded!
  const app02 = await host.loadLazyModule(`${BUILD_DIR}/mods/app02.wasm`);
  const r2 = JSON.parse(host.decodeBoxedResult(app02.modId, "runApp02", host.callRaw(app02.modId, "runApp02")));
  assert.deepEqual(r2, {
    sum: 123,
    counter: 57,
    isInstance: true,
    calls: 2,
    log: ["app01:8", "app02:57"],
  });
  console.log("  [PASS] app02 reused auto-loaded lib01:", JSON.stringify(r2));
}

for (const stress of [0, 1]) {
  await runPreloadScenario(stress);
  await runAutoLoadScenario(stress);
}
console.log("\nALL ES IMPORT TESTS PASSED (stress=0 and stress=1)!");
