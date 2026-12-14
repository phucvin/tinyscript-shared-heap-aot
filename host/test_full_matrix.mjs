import assert from "node:assert/strict";
import { SharedRealmHost } from "./shared-realm-host.mjs";

const BUILD_DIR = process.argv[2] ?? "build";
const RT_WASM = `${BUILD_DIR}/tinyscript-runtime-core.wasm`;

async function testHardeningAndUnloading(stressInterval) {
  console.log(`\n=== Full Matrix: Hardening + Relocation + Unloading (GC stress=${stressInterval}) ===`);
  const host = await SharedRealmHost.create(RT_WASM);
  if (stressInterval > 0) host.rt.ta_wasm_host_stress(stressInterval);

  // 1. Primary module
  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);
  const stateRaw = host.callRaw(0, "createState");
  const stateHandle = host.boxExportResult(0, "createState", stateRaw);
  const statePin = host.pin(stateHandle);

  // 2. Load 3 independently compiled --linked modules (all compiled at 0x60000000 -> auto-relocated!)
  const m1 = await host.loadLazyModule(`${BUILD_DIR}/mods/math_plugin.wasm`);
  const m2 = await host.loadLazyModule(`${BUILD_DIR}/mods/formatter_plugin.wasm`);
  const m3 = await host.loadLazyModule(`${BUILD_DIR}/mods/hardening_plugin.wasm`);
  console.log(
    `  Loaded 3 lazy modules: m1=(id=${m1.modId}, 0x${m1.literalBase.toString(16)}), ` +
    `m2=(id=${m2.modId}, 0x${m2.literalBase.toString(16)}), ` +
    `m3=(id=${m3.modId}, 0x${m3.literalBase.toString(16)})`
  );
  assert.equal(m1.literalBase, 0x60000000);
  assert.ok(m2.literalBase > m1.literalBase);
  assert.ok(m3.literalBase > m2.literalBase);

  // 3. Re-entrant calls: Mod0 -> Mod3 -> Mod0 callback -> Mod1 closure
  const mod1ClosureRaw = host.callRaw(m1.modId, "enrichAndMakeMultiplier", stateHandle, 10, 5);
  const mod1Closure = host.boxExportResult(m1.modId, "enrichAndMakeMultiplier", mod1ClosureRaw);
  const mod1Pin = host.pin(mod1Closure);
  const mod0CbRaw = host.callRaw(0, "makeAppCallback", 7);
  const mod0Cb = host.boxExportResult(0, "makeAppCallback", mod0CbRaw);
  const mod0Pin = host.pin(mod0Cb);
  const reentRaw = host.callRaw(m3.modId, "reentrant", stateHandle, mod0Cb, mod1Closure);
  const reentStr = host.decodeBoxedResult(m3.modId, "reentrant", reentRaw);
  host.unpin(mod0Pin);
  // mod0Cb(10) = 17, mod1Closure(17) = 17*10 + 5 = 175
  assert.equal(reentStr, "reentrant:17:175");
  console.log("  [PASS] Re-entrant Mod0 <-> Mod3 <-> Mod1:", reentStr);

  // 4. Cross-module constructors (new Counter, new CustomCtor)
  const counterRaw = host.callRaw(m3.modId, "getCounterClass");
  const counterHandle = host.boxExportResult(m3.modId, "getCounterClass", counterRaw);
  const counterPin = host.pin(counterHandle);
  const customRaw = host.callRaw(m3.modId, "getCustomCtor");
  const customHandle = host.boxExportResult(m3.modId, "getCustomCtor", customRaw);
  const customPin = host.pin(customHandle);
  const ctorJson = host.decodeBoxedResult(0, "testConstruct", host.callRaw(0, "testConstruct", counterHandle, customHandle));
  host.unpin(counterPin);
  host.unpin(customPin);
  const ctorRes = JSON.parse(ctorJson);
  assert.deepEqual(ctorRes, {
    label: "alpha",
    value: 15,
    next: 15,
    isInstance: true,
    custom: { custom: true, label: "custom:beta" },
  });
  console.log("  [PASS] Cross-module constructors:", ctorJson);

  // 5. Cross-module exceptions (throw in Mod3, catch in Mod0)
  const throwerRaw = host.callRaw(m3.modId, "makeThrower");
  const throwerHandle = host.boxExportResult(m3.modId, "makeThrower", throwerRaw);
  const throwerPin = host.pin(throwerHandle);
  const tcJson = host.decodeBoxedResult(0, "testTryCatch", host.callRaw(0, "testTryCatch", throwerHandle));
  host.unpin(throwerPin);
  const tcRes = JSON.parse(tcJson);
  assert.deepEqual(tcRes, {
    okRes: "ok:clean",
    caught: "boom-from-hardening:cross-mod",
    afterRes: "ok:recovered",
  });
  console.log("  [PASS] Cross-module try/catch:", tcJson);

  // 6. Cross-module async/await (relocated tinyscript.bc constant pool + promise drain)
  const promiseRaw = host.callRaw(m3.modId, "asyncCompute", stateHandle, mod1Closure);
  const promiseBits = host.boxExportResult(m3.modId, "asyncCompute", promiseRaw);
  const asyncRes = host.awaitPromise(promiseBits);
  host.unpin(mod1Pin);
  // mod1Closure(7) = 75
  assert.equal(asyncRes, "async-ok|from-app|75");
  console.log("  [PASS] Cross-module async/await (relocated tinyscript.bc):", asyncRes);

  // 7. Unload while a literal string from m3 is STILL referenced on the shared heap
  const ephRaw = host.callRaw(m3.modId, "makeEphemeralString");
  const ephHandle = host.boxExportResult(m3.modId, "makeEphemeralString", ephRaw);
  host.callRaw(0, "holdRef", stateHandle, ephHandle);
  host.rt.ta_wasm_host_keep(0n); // clear keep slot
  host.unloadModule(m3.modId);
  // The string literal held in state.held MUST still be safely readable!
  const stillAlive = host.decodeBoxedResult(0, "readHeld", host.callRaw(0, "readHeld", stateHandle));
  assert.equal(stillAlive, "ephemeral-literal-from-unloaded-mod");
  console.log("  [PASS] Unload-while-referenced safety:", stillAlive);

  // Now clear the reference and GC -> m3's literal_base range is reclaimed!
  host.callRaw(0, "clearHeld", stateHandle);
  host.unpin(statePin);
  host.rt.ta_wasm_host_gc();

  // 8. Unload m2 and verify slot + literal_base reuse
  const m2Id = m2.modId;
  const m2Base = m2.literalBase;
  host.unloadModule(m2Id);
  const reloaded = await host.loadLazyModule(`${BUILD_DIR}/mods/formatter_plugin.wasm`);
  assert.equal(reloaded.modId, m2Id, "Expected unloaded slot ID to be reused");
  assert.equal(reloaded.literalBase, m2Base, "Expected unloaded literal_base range to be reused");
  console.log(`  [PASS] Slot & literal_base reuse: id=${reloaded.modId}, base=0x${reloaded.literalBase.toString(16)}`);

  // 9. 20 load/unload cycles (> TA_HOST_MAX_MODULES = 16) to verify zero slot/range leaks
  host.unloadModule(reloaded.modId);
  for (let i = 0; i < 20; i++) {
    const tmp = await host.loadLazyModule(`${BUILD_DIR}/mods/formatter_plugin.wasm`);
    assert.equal(tmp.modId, m2Id);
    assert.equal(tmp.literalBase, m2Base);
    host.unloadModule(tmp.modId);
  }
  console.log("  [PASS] 20 sequential load/unload cycles (>16 slots) with zero leaks");
}

async function testGuestInitiatedLoading(stressInterval) {
  console.log(`\n=== Full Matrix: Guest-Initiated Lazy Loading via tinyscript:host (GC stress=${stressInterval}) ===`);
  const host = await SharedRealmHost.create(RT_WASM);
  if (stressInterval > 0) host.rt.ta_wasm_host_stress(stressInterval);

  host.registerModule("dynamic_plugin", `${BUILD_DIR}/mods/dynamic_plugin.wasm`);
  host.registerModule("async_plugin", `${BUILD_DIR}/mods/async_plugin.wasm`);

  await host.openPrimary(`${BUILD_DIR}/mods/guest_app.wasm`);

  // 1. Synchronous guest-initiated lazy load: request("module.load", ["dynamic_plugin"])
  const syncJson = host.decodeBoxedResult(0, "testSyncLazyLoad", host.callRaw(0, "testSyncLazyLoad"));
  const syncRes = JSON.parse(syncJson);
  assert.deepEqual(syncRes, {
    modId: 1,
    g1: "hello-from-dynamic:guest#1",
    boxName: "b1",
    boxLen: 2,
    isInstance: true,
    caught: "dynamic-err:sync-test",
  });
  console.log("  [PASS] Sync guest request('module.load'):", syncJson);

  // 2. Asynchronous guest-initiated lazy load: await requestAsync("module.load", ["async_plugin"])
  const asyncPromiseRaw = host.callRaw(0, "testAsyncLazyLoad");
  const asyncPromiseBits = host.boxExportResult(0, "testAsyncLazyLoad", asyncPromiseRaw);
  await host.flushAsyncRequests();
  const asyncJson = host.awaitPromise(asyncPromiseBits);
  const asyncRes = JSON.parse(asyncJson);
  assert.deepEqual(asyncRes, {
    modId: 2,
    res: "async-plugin:lazy=42",
  });
  console.log("  [PASS] Async guest requestAsync('module.load'):", asyncJson);
}

for (const stress of [0, 1]) {
  await testHardeningAndUnloading(stress);
  await testGuestInitiatedLoading(stress);
}
console.log("\nALL FULL-MATRIX TESTS PASSED (stress=0 and stress=1)!");
