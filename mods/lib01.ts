let calls = 0;

export const sharedLog: string[] = [];

export function add(a: number, b: number): number {
  calls++;
  return a + b;
}

export function getCallCount(): number {
  return calls;
}

export class Counter {
  label: string;
  value: number;
  constructor(label: string, init: number) {
    this.label = label;
    this.value = init;
  }
  inc(n: number): number {
    this.value += n;
    sharedLog.push(this.label + ":" + this.value);
    return this.value;
  }
}
