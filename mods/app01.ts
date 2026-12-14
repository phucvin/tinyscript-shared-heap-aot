import { add, Counter, sharedLog, getCallCount } from "./lib01";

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
