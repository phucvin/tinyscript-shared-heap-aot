const g: any = globalThis;
if (!g.__modules) g.__modules = {};

let dynamicCalls = 0;

class DynamicBox {
  name: string;
  items: number[];
  constructor(name: string, seed: number) {
    this.name = name;
    this.items = [seed];
  }
  add(x: number): number {
    this.items.push(x);
    return this.items.length;
  }
}

g.__modules["dynamic_plugin"] = {
  greet(who: string): string {
    dynamicCalls++;
    return "hello-from-dynamic:" + who + "#" + dynamicCalls;
  },
  fail(tag: string): string {
    throw new Error("dynamic-err:" + tag);
  },
  Box: DynamicBox,
};
