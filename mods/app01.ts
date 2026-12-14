import { add, Counter, sharedLog, getCallCount, fib, fastAdd } from "./lib01";

function localAdd(a: number, b: number): number {
  return a + b;
}

export function runApp01(): string {
  const sum = add(10, 20);
  const c = new Counter("app01", 5);
  c.inc(3);
  return JSON.stringify({
    sum,
    counter: c.value,
    isInstance: c instanceof Counter,
    calls: getCallCount(),
    log: sharedLog,
  });
}

export function benchFibFromLib(n: number): number {
  return fib(n);
}

export function benchLocalAddLoop(iters: number): number {
  let acc = 0;
  for (let i = 0; i < iters; i++) {
    acc = localAdd(acc, 1);
  }
  return acc;
}

export function benchCrossAddLoop(iters: number): number {
  let acc = 0;
  for (let i = 0; i < iters; i++) {
    acc = fastAdd(acc, 1);
  }
  return acc;
}
