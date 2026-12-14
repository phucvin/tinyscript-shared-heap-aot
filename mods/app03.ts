import { signal, computed, effect, batch, untracked, sharedSignal } from "./lib02";

const sharedQty = sharedSignal<number>("cart.qty", 2);
const sharedPrice = sharedSignal<number>("cart.price", 25);
const sharedCoupon = sharedSignal<number>("cart.coupon", 0);

export function runLocalPushPullTests(): string {
  // 1. Laziness: unread computed does not evaluate on signal writes
  const s = signal(1);
  let lazyRuns = 0;
  const lazyComp = computed(() => {
    lazyRuns++;
    return s.get() * 10;
  });
  s.set(2);
  s.set(3);
  const lazyRunsBeforeRead = lazyRuns;
  const lazyVal1 = lazyComp.get();
  const lazyVal2 = lazyComp.get();
  const lazyRunsAfterRead = lazyRuns;

  // 2. Glitch-free diamond: base -> (left, right) -> diamond
  const base = signal(10);
  let leftRuns = 0;
  let rightRuns = 0;
  let diamondRuns = 0;
  const left = computed(() => {
    leftRuns++;
    return base.get() * 2;
  });
  const right = computed(() => {
    rightRuns++;
    return base.get() + 5;
  });
  const diamond = computed(() => {
    diamondRuns++;
    return left.get() + right.get();
  });
  const diamondLog: number[] = [];
  const disposeDiamond = effect(() => {
    diamondLog.push(diamond.get());
  });
  base.set(20);
  disposeDiamond();

  // 3. Early cutoff: downstream computed & effect skip when derived boolean is unchanged
  const amount = signal(40);
  let shipCheckRuns = 0;
  let badgeRuns = 0;
  let badgeEffectRuns = 0;
  const isFreeShipping = computed(() => {
    shipCheckRuns++;
    return amount.get() >= 100;
  });
  const badge = computed(() => {
    badgeRuns++;
    return isFreeShipping.get() ? "FREE" : "PAID";
  });
  const badgeLog: string[] = [];
  const disposeBadge = effect(() => {
    badgeEffectRuns++;
    badgeLog.push(badge.get());
  });
  amount.set(60);   // still PAID -> cutoff
  amount.set(120);  // flips to FREE -> propagates
  amount.set(150);  // still FREE -> cutoff
  disposeBadge();

  // 4. Dynamic dependency switching: inactive branch writes do not recompute
  const useCoupon = signal(false);
  const coupon = signal(5);
  const fallback = signal(1);
  let dynRuns = 0;
  const discount = computed(() => {
    dynRuns++;
    return useCoupon.get() ? coupon.get() : fallback.get();
  });
  const dynVal1 = discount.get();
  coupon.set(10); // inactive branch
  const dynVal2 = discount.get();
  const dynRunsAfterInactive = dynRuns;
  useCoupon.set(true);
  const dynVal3 = discount.get();
  fallback.set(99); // old branch pruned
  const dynVal4 = discount.get();
  const dynRunsFinal = dynRuns;

  // 5. Batching + untracked + effect cleanup & disposal
  const x = signal(1);
  const y = signal(2);
  const z = signal(100);
  let batchEffectRuns = 0;
  let cleanups = 0;
  let lastSum = 0;
  const disposeBatch = effect(() => {
    batchEffectRuns++;
    lastSum = x.get() + y.get() + untracked(() => z.get());
    return () => {
      cleanups++;
    };
  });
  z.set(200); // untracked -> no rerun
  const runsAfterUntracked = batchEffectRuns;
  batch(() => {
    x.set(10);
    y.set(20);
  });
  const runsAfterBatch = batchEffectRuns;
  const sumAfterBatch = lastSum;
  disposeBatch();
  const cleanupsAfterDispose = cleanups;
  x.set(50); // disposed -> no rerun
  const runsAfterDispose = batchEffectRuns;

  return JSON.stringify({
    lazy: {
      runsBeforeRead: lazyRunsBeforeRead,
      runsAfterRead: lazyRunsAfterRead,
      val1: lazyVal1,
      val2: lazyVal2,
    },
    diamond: {
      leftRuns,
      rightRuns,
      diamondRuns,
      log: diamondLog,
    },
    earlyCutoff: {
      shipCheckRuns,
      badgeRuns,
      badgeEffectRuns,
      log: badgeLog,
    },
    dynamicDeps: {
      vals: [dynVal1, dynVal2, dynVal3, dynVal4],
      runsAfterInactive: dynRunsAfterInactive,
      runsFinal: dynRunsFinal,
    },
    batching: {
      runsAfterUntracked,
      runsAfterBatch,
      sumAfterBatch,
      cleanupsAfterDispose,
      runsAfterDispose,
    },
  });
}

export function updateCartSingle(qty: number): string {
  sharedQty.set(qty);
  return getCartState();
}

export function updateCartBatch(qty: number, price: number, coupon: number): string {
  batch(() => {
    sharedQty.set(qty);
    sharedPrice.set(price);
    sharedCoupon.set(coupon);
  });
  return getCartState();
}

export function getCartState(): string {
  return JSON.stringify({
    qty: sharedQty.peek(),
    price: sharedPrice.peek(),
    coupon: sharedCoupon.peek(),
  });
}

export function benchCrossCartBatch(iters: number): number {
  for (let i = 1; i <= iters; i++) {
    const q = (i % 10) + 1;
    const p = 20 + (i % 5) * 5;
    const c = (i % 3) * 10;
    batch(() => {
      sharedQty.set(q);
      sharedPrice.set(p);
      sharedCoupon.set(c);
    });
  }
  return sharedQty.peek() * sharedPrice.peek() - sharedCoupon.peek();
}
