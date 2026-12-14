import { signal, computed, effect, batch } from "./lib02";

// 1. Diamond DAG: source -> (left, right) -> sum -> effect
export function benchDiamond(iters: number): number {
  const src = signal(0);
  const left = computed(() => src.get() * 2);
  const right = computed(() => src.get() + 5);
  const sum = computed(() => left.get() + right.get());
  let acc = 0;
  const dispose = effect(() => {
    acc += sum.get();
  });
  for (let i = 1; i <= iters; i++) {
    src.set(i);
  }
  dispose();
  return acc;
}

// 2. Deep Chain: source -> c1 -> c2 -> ... -> cDepth -> effect
export function benchDeepChain(depth: number, iters: number): number {
  const src = signal(0);
  let cur: any = src;
  for (let d = 0; d < depth; d++) {
    const prev = cur;
    cur = computed(() => prev.get() + 1);
  }
  const leaf = cur;
  let acc = 0;
  const dispose = effect(() => {
    acc += leaf.get();
  });
  for (let i = 1; i <= iters; i++) {
    src.set(i);
  }
  dispose();
  return acc;
}

// 3. Wide Fan-out: 1 source -> width computeds -> 1 aggregating effect
export function benchWideFanout(width: number, iters: number): number {
  const src = signal(0);
  const nodes: any[] = [];
  for (let w = 0; w < width; w++) {
    const offset = w + 1;
    nodes.push(computed(() => src.get() + offset));
  }
  let acc = 0;
  const dispose = effect(() => {
    let s = 0;
    for (let w = 0; w < nodes.length; w++) {
      s += nodes[w].get();
    }
    acc += s;
  });
  for (let i = 1; i <= iters; i++) {
    src.set(i);
  }
  dispose();
  return acc;
}

// 4. Early Cutoff: source -> parity (unchanged on +2 steps) -> width downstream computeds -> effect
export function benchEarlyCutoff(width: number, iters: number): number {
  const src = signal(0);
  const isEven = computed(() => (src.get() & 1) === 0);
  const downstream: any[] = [];
  for (let w = 0; w < width; w++) {
    const k = w + 1;
    downstream.push(computed(() => (isEven.get() ? k : -k)));
  }
  let effectRuns = 0;
  let lastSum = 0;
  const dispose = effect(() => {
    effectRuns++;
    let s = 0;
    for (let w = 0; w < downstream.length; w++) {
      s += downstream[w].get();
    }
    lastSum = s;
  });
  for (let i = 1; i <= iters; i++) {
    src.set(i * 2); // always even -> early cutoff at isEven
  }
  dispose();
  return effectRuns * 1000000 + lastSum;
}

// 5. Batched Multi-Source Update: 3 sources -> gross -> net -> tier + 2 effects (same shape as app03+app04)
export function benchBatchedCart(iters: number): number {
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
  const d1 = effect(() => {
    acc += net.get();
  });
  const d2 = effect(() => {
    tierChanges += tier.get() + 1;
  });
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

// 6. Memory retention benchmark: allocate N live (signal, computed, effect) triples and retain them
let retained: any[] = [];

export function allocLiveTriples(count: number): number {
  retained = [];
  let sum = 0;
  for (let i = 0; i < count; i++) {
    const s = signal(i);
    const c = computed(() => s.get() * 2 + 1);
    const d = effect(() => {
      sum += c.get();
    });
    retained.push({ s, c, d });
  }
  return sum;
}

export function clearLiveTriples(): number {
  const n = retained.length;
  for (let i = 0; i < n; i++) {
    retained[i].d();
  }
  retained = [];
  return n;
}
