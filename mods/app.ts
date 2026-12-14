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
