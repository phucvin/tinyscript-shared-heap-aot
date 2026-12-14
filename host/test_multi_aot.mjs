import { SharedRealmHost } from "./shared-realm-host.mjs";

const BUILD_DIR = process.argv[2] ?? "build";

async function runScenario(stressInterval) {
  console.log(`\n=== Shared-Realm Multi-Module AOT Test (GC stress=${stressInterval}) ===`);
  const host = await SharedRealmHost.create(`${BUILD_DIR}/tinyscript-runtime-core.wasm`);
  if (stressInterval > 0) host.rt.ta_wasm_host_stress(stressInterval);

  // 1. Open Module 0 (app.wasm)
  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);
  const stateRaw = host.callRaw(0, "createState");
  const stateHandle = host.boxExportResult(0, "createState", stateRaw);
  console.log("1. Module 0 created shared JS state handle:", stateRaw, "-> boxed:", `0x${stateHandle.toString(16)}`);

  // 2. Lazily load Module 1 (math_plugin.wasm) on demand into the SAME live runtime & heap (auto literal_base)
  const m1 = await host.loadLazyModule(`${BUILD_DIR}/mods/math_plugin.wasm`);
  console.log(`2. Lazily loaded Module 1 (id=${m1.modId}, base=0x${m1.literalBase.toString(16)}, ${m1.bytes} B, ${m1.loadMs.toFixed(2)} ms)`);

  // Pass Module 0's live JS object handle directly to Module 1 (zero serialization)
  const closureRaw = host.callRaw(m1.modId, "enrichAndMakeMultiplier", stateHandle, 10, 5);
  const closureHandle = host.boxExportResult(m1.modId, "enrichAndMakeMultiplier", closureRaw);
  console.log("3. Module 1 mutated state in-place & returned JS closure handle:", closureRaw, "-> boxed:", `0x${closureHandle.toString(16)}`);

  // 3. Pass Module 1's closure back to Module 0 -> Array.prototype.map invokes Module 1's AOT WASM closure
  const sumRaw = host.callRaw(0, "applyClosureToItems", stateHandle, closureHandle);
  const sum = host.decodeBoxedResult(0, "applyClosureToItems", sumRaw);
  const callsAfterMapRaw = host.callRaw(m1.modId, "getCallCount");
  const callsAfterMap = host.decodeBoxedResult(m1.modId, "getCallCount", callsAfterMapRaw);
  console.log(`4. Module 0 ran state.items.map(mod1Closure) -> sum=${sum} (expected 120), mod1 callCount=${callsAfterMap} (expected 4)`);
  if (sum !== 120 || callsAfterMap !== 4) throw new Error("Mismatch in step 4!");

  // 4. Lazily load Module 2 (formatter_plugin.wasm) on demand (auto-relocated from 0x60000000!)
  const m2 = await host.loadLazyModule(`${BUILD_DIR}/mods/formatter_plugin.wasm`);
  console.log(`5. Lazily loaded Module 2 (id=${m2.modId}, base=0x${m2.literalBase.toString(16)}, ${m2.bytes} B, ${m2.loadMs.toFixed(2)} ms)`);
  if (m2.literalBase === m1.literalBase) throw new Error("Expected auto-relocated literalBase for Module 2!");

  // Module 2 invokes Module 1's AOT WASM closure directly & combines strings from all 3 modules
  const fmtRaw = host.callRaw(m2.modId, "formatWithClosure", stateHandle, closureHandle);
  const fmtStr = host.decodeBoxedResult(m2.modId, "formatWithClosure", fmtRaw);
  const callsAfterMod2Raw = host.callRaw(m1.modId, "getCallCount");
  const callsAfterMod2 = host.decodeBoxedResult(m1.modId, "getCallCount", callsAfterMod2Raw);
  console.log(`6. Module 2 invoked mod1Closure(100) directly -> "${fmtStr}", mod1 callCount=${callsAfterMod2} (expected 5)`);
  if (fmtStr !== "mod2|from-app|enriched-by-math-plugin|fn(100)=1005" || callsAfterMod2 !== 5) {
    throw new Error(`Mismatch in step 6: got "${fmtStr}" / calls=${callsAfterMod2}`);
  }

  // 5. Inspect shared JS object from Module 0 via JSON.stringify
  const jsonRaw = host.callRaw(0, "inspectState", stateHandle);
  const jsonStr = host.decodeBoxedResult(0, "inspectState", jsonRaw);
  console.log(`7. Module 0 JSON.stringify(state) -> ${jsonStr}`);
  const parsed = JSON.parse(jsonStr);
  if (parsed.total !== 120 || parsed.plugin1 !== "enriched-by-math-plugin" || parsed.formatted !== fmtStr) {
    throw new Error("Mismatch in final shared state!");
  }
  console.log("PASS! All 3 AOT WASM modules shared one live runtime instance & JS heap cleanly.");
}

await runScenario(0);
await runScenario(1);
