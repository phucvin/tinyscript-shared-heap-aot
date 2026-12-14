let callCount = 0;

export function enrichAndMakeMultiplier(state: any, factor: number, offset: number) {
  state.items.push(4);
  state.plugin1 = "enriched-by-math-plugin";
  return (x: number): number => {
    callCount++;
    return x * factor + offset;
  };
}

export function getCallCount(): number {
  return callCount;
}
