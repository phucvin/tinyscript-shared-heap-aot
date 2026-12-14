export function createState() {
  return { tag: "from-app", items: [1, 2, 3], total: 0 };
}

export function applyClosureToItems(state: any, fn: (x: number) => number): number {
  state.items = state.items.map(fn);
  let sum = 0;
  for (let i = 0; i < state.items.length; i++) {
    sum += state.items[i];
  }
  state.total = sum;
  return sum;
}

export function inspectState(state: any): string {
  return JSON.stringify(state);
}

export function makeAppCallback(bias: number): any {
  return (x: number): number => x + bias;
}

export function testConstruct(CounterCtor: any, CustomCtor: any): string {
  const c = new CounterCtor("alpha", 10);
  const next = c.inc(5);
  const custom = new CustomCtor("beta");
  return JSON.stringify({
    label: c.label,
    value: c.value,
    next,
    isInstance: c instanceof CounterCtor,
    custom,
  });
}

export function testTryCatch(thrower: any): string {
  const okRes = thrower(false, "clean");
  let caught = "none";
  try {
    thrower(true, "cross-mod");
  } catch (e: any) {
    caught = e.message;
  }
  const afterRes = thrower(false, "recovered");
  return JSON.stringify({ okRes, caught, afterRes });
}

export function holdRef(state: any, val: any): void {
  state.held = val;
}

export function readHeld(state: any): string {
  return String(state.held);
}

export function clearHeld(state: any): void {
  state.held = null;
}
