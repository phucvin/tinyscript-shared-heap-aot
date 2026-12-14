import * as lib01 from "./lib01";

export function runApp02(): string {
  const sum = lib01.add(100, 23);
  const c = new lib01.Counter("app02", 50);
  c.inc(7);
  return JSON.stringify({
    sum,
    counter: c.value,
    isInstance: c instanceof lib01.Counter,
    calls: lib01.getCallCount(),
    log: lib01.sharedLog,
  });
}
