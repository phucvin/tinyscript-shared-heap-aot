class Counter {
  label: string;
  value: number;
  constructor(label: string, init: number) {
    this.label = label;
    this.value = init;
  }
  inc(n: number): number {
    this.value += n;
    return this.value;
  }
}

function CustomCtor(label: string): any {
  return { custom: true, label: "custom:" + label };
}

export function getCounterClass(): any {
  return Counter;
}

export function getCustomCtor(): any {
  return CustomCtor;
}

export function reentrant(state: any, mod0Cb: (x: number) => number, mod2Fn: (x: number) => number): string {
  const a = mod0Cb(10);
  const b = mod2Fn(a);
  state.reentrantSeen = "reentrant:" + a + ":" + b;
  return state.reentrantSeen;
}

export function makeThrower(): any {
  return (shouldThrow: boolean, msg: string): string => {
    if (shouldThrow) {
      throw new Error("boom-from-hardening:" + msg);
    }
    return "ok:" + msg;
  };
}

export async function asyncCompute(state: any, fn: (x: number) => number): Promise<string> {
  const val = await Promise.resolve(fn(7));
  const out = "async-ok|" + state.tag + "|" + val;
  state.asyncResult = out;
  return out;
}

export function makeEphemeralString(): string {
  return "ephemeral-literal-from-unloaded-mod";
}
