import assert from "node:assert/strict";
import { SharedRealmHost } from "./shared-realm-host.mjs";

const BUILD_DIR = process.argv[2] ?? "build";
const RT_WASM = `${BUILD_DIR}/tinyscript-runtime-core.wasm`;

function callJSON(host, modId, fnName, ...args) {
  return JSON.parse(host.decodeBoxedResult(modId, fnName, host.callRaw(modId, fnName, ...args)));
}

function assertLocalPushPull(local) {
  assert.deepEqual(local, {
    lazy: {
      runsBeforeRead: 0,
      runsAfterRead: 1,
      val1: 30,
      val2: 30,
    },
    diamond: {
      leftRuns: 2,
      rightRuns: 2,
      diamondRuns: 2,
      log: [35, 65],
    },
    earlyCutoff: {
      shipCheckRuns: 4,
      badgeRuns: 2,
      badgeEffectRuns: 2,
      log: ["PAID", "FREE"],
    },
    dynamicDeps: {
      vals: [1, 1, 10, 10],
      runsAfterInactive: 1,
      runsFinal: 2,
    },
    batching: {
      runsAfterUntracked: 1,
      runsAfterBatch: 2,
      sumAfterBatch: 230,
      cleanupsAfterDispose: 2,
      runsAfterDispose: 2,
    },
  });
}

function verifyCrossAppSignals(host, app03, app04) {
  // 1. Local push-pull invariants in app03
  const local = callJSON(host, app03.modId, "runLocalPushPullTests");
  assertLocalPushPull(local);
  console.log("  [PASS] app03 local push-pull invariants (lazy, diamond, early cutoff, dynamic deps, batching)");

  // 2. app04 subscribes to shared cart signals initialized by app03 (qty=2, price=25, coupon=0 -> gross=50, net=50, tier=STD)
  const t0 = callJSON(host, app04.modId, "startTelemetry");
  assert.deepEqual(t0, {
    gross: 50,
    net: 50,
    tier: "STD",
    grossRuns: 1,
    netRuns: 1,
    tierRuns: 1,
    netEffectRuns: 1,
    tierEffectRuns: 1,
    netLog: [50],
    tierLog: ["STD"],
    active: true,
  });
  console.log("  [PASS] app04 subscribed to app03 shared signals:", JSON.stringify(t0));

  // 3. Single write in app03: qty=3 -> gross=75, net=75, tier still STD (cross-module early cutoff on tierEffect!)
  const c1 = callJSON(host, app03.modId, "updateCartSingle", 3);
  assert.deepEqual(c1, { qty: 3, price: 25, coupon: 0 });
  const t1 = callJSON(host, app04.modId, "getTelemetry");
  assert.deepEqual(t1, {
    gross: 75,
    net: 75,
    tier: "STD",
    grossRuns: 2,
    netRuns: 2,
    tierRuns: 2,
    netEffectRuns: 2,
    tierEffectRuns: 1,
    netLog: [50, 75],
    tierLog: ["STD"],
    active: true,
  });
  console.log("  [PASS] app03 single write -> app04 net updated, tier effect cut off");

  // 4. Batched write in app03: qty=5, price=30, coupon=20 -> gross=150, net=130, tier=PLUS (only 1 flush!)
  const c2 = callJSON(host, app03.modId, "updateCartBatch", 5, 30, 20);
  assert.deepEqual(c2, { qty: 5, price: 30, coupon: 20 });
  const t2 = callJSON(host, app04.modId, "getTelemetry");
  assert.deepEqual(t2, {
    gross: 150,
    net: 130,
    tier: "PLUS",
    grossRuns: 3,
    netRuns: 3,
    tierRuns: 3,
    netEffectRuns: 3,
    tierEffectRuns: 2,
    netLog: [50, 75, 130],
    tierLog: ["STD", "PLUS"],
    active: true,
  });
  console.log("  [PASS] app03 batched write -> app04 coalesced into single flush (tier=PLUS)");

  // 5. Batched write in app03 crossing VIP threshold: qty=10, price=25, coupon=10 -> gross=250, net=240, tier=VIP
  callJSON(host, app03.modId, "updateCartBatch", 10, 25, 10);
  const t3 = callJSON(host, app04.modId, "getTelemetry");
  assert.deepEqual(t3, {
    gross: 250,
    net: 240,
    tier: "VIP",
    grossRuns: 4,
    netRuns: 4,
    tierRuns: 4,
    netEffectRuns: 4,
    tierEffectRuns: 3,
    netLog: [50, 75, 130, 240],
    tierLog: ["STD", "PLUS", "VIP"],
    active: true,
  });
  console.log("  [PASS] app03 batched write -> app04 transitioned to VIP");

  // 6. Dispose app04 effects; subsequent app03 writes must NOT trigger app04 effects,
  //    while lazy computeds remain pullable on demand via peek().
  const stopped = host.decodeBoxedResult(
    app04.modId,
    "stopTelemetry",
    host.callRaw(app04.modId, "stopTelemetry"),
  );
  assert.equal(stopped, true);
  callJSON(host, app03.modId, "updateCartSingle", 1); // gross=25, net=15, tier=STD
  const t4 = callJSON(host, app04.modId, "getTelemetry");
  assert.deepEqual(t4, {
    gross: 25,
    net: 15,
    tier: "STD",
    grossRuns: 5,
    netRuns: 5,
    tierRuns: 5,
    netEffectRuns: 4,
    tierEffectRuns: 3,
    netLog: [50, 75, 130, 240],
    tierLog: ["STD", "PLUS", "VIP"],
    active: false,
  });
  console.log("  [PASS] app04 effects disposed; app03 writes no longer push to app04, lazy pull still accurate");
}

async function runPreloadScenario(stressInterval) {
  console.log(`\n=== Signals Test: Preload lib02 -> load app03 & app04 (GC stress=${stressInterval}) ===`);
  const host = await SharedRealmHost.create(RT_WASM);
  if (stressInterval > 0) host.rt.ta_wasm_host_stress(stressInterval);

  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);
  const lib02 = await host.loadLazyModule(`${BUILD_DIR}/mods/lib02.wasm`);
  console.log(`  Loaded lib02 (id=${lib02.modId}, base=0x${lib02.literalBase.toString(16)}, ${lib02.bytes} B)`);
  const app03 = await host.loadLazyModule(`${BUILD_DIR}/mods/app03.wasm`);
  console.log(`  Loaded app03 (id=${app03.modId}, base=0x${app03.literalBase.toString(16)}, ${app03.bytes} B)`);
  const app04 = await host.loadLazyModule(`${BUILD_DIR}/mods/app04.wasm`);
  console.log(`  Loaded app04 (id=${app04.modId}, base=0x${app04.literalBase.toString(16)}, ${app04.bytes} B)`);

  verifyCrossAppSignals(host, app03, app04);
}

async function runAutoLoadScenario(stressInterval) {
  console.log(`\n=== Signals Test: Auto-load lib02 from app03, reused by app04 (GC stress=${stressInterval}) ===`);
  const host = await SharedRealmHost.create(RT_WASM);
  if (stressInterval > 0) host.rt.ta_wasm_host_stress(stressInterval);

  host.registerModule("lib02", `${BUILD_DIR}/mods/lib02.wasm`);
  await host.openPrimary(`${BUILD_DIR}/mods/app.wasm`);

  const app03 = await host.loadLazyModule(`${BUILD_DIR}/mods/app03.wasm`);
  const app04 = await host.loadLazyModule(`${BUILD_DIR}/mods/app04.wasm`);

  verifyCrossAppSignals(host, app03, app04);
}

for (const stress of [0, 1]) {
  await runPreloadScenario(stress);
  await runAutoLoadScenario(stress);
}
console.log("\nALL PUSH-PULL SIGNALS TESTS PASSED (stress=0 and stress=1)!");
