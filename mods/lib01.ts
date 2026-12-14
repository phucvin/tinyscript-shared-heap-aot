let calls = 0;

export const sharedLog: string[] = [];

export function add(a: number, b: number): number {
  calls++;
  return a + b;
}

export function getCallCount(): number {
  return calls;
}

export function fib(n: number): number {
  if (n <= 1) return n;
  return fib(n - 1) + fib(n - 2);
}

export function fastAdd(a: number, b: number): number {
  return a + b;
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
