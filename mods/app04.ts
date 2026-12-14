import * as signals from "./lib02";

const qty = signals.sharedSignal<number>("cart.qty", 0);
const price = signals.sharedSignal<number>("cart.price", 0);
const coupon = signals.sharedSignal<number>("cart.coupon", 0);

let grossRuns = 0;
let netRuns = 0;
let tierRuns = 0;
let netEffectRuns = 0;
let tierEffectRuns = 0;
const netLog: number[] = [];
const tierLog: string[] = [];

const gross = signals.computed(() => {
  grossRuns++;
  return qty.get() * price.get();
});

const net = signals.computed(() => {
  netRuns++;
  const value = gross.get() - coupon.get();
  return value > 0 ? value : 0;
});

const tier = signals.computed(() => {
  tierRuns++;
  const n = net.get();
  if (n >= 200) return "VIP";
  if (n >= 100) return "PLUS";
  return "STD";
});

let disposeNet: (() => void) | null = null;
let disposeTier: (() => void) | null = null;

export function startTelemetry(): string {
  if (disposeNet === null) {
    disposeNet = signals.effect(() => {
      netEffectRuns++;
      netLog.push(net.get());
    });
  }
  if (disposeTier === null) {
    disposeTier = signals.effect(() => {
      tierEffectRuns++;
      tierLog.push(tier.get());
    });
  }
  return getTelemetry();
}

export function stopTelemetry(): boolean {
  let stopped = false;
  if (disposeNet !== null) {
    disposeNet();
    disposeNet = null;
    stopped = true;
  }
  if (disposeTier !== null) {
    disposeTier();
    disposeTier = null;
    stopped = true;
  }
  return stopped;
}

export function getTelemetry(): string {
  return JSON.stringify({
    gross: gross.peek(),
    net: net.peek(),
    tier: tier.peek(),
    grossRuns,
    netRuns,
    tierRuns,
    netEffectRuns,
    tierEffectRuns,
    netLog,
    tierLog,
    active: disposeNet !== null && disposeTier !== null,
  });
}
