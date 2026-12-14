export function formatWithClosure(state: any, fn: (x: number) => number): string {
  const sample = fn(100);
  const out = "mod2|" + state.tag + "|" + state.plugin1 + "|fn(100)=" + sample;
  state.formatted = out;
  return out;
}
