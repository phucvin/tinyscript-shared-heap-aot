const g: any = globalThis;
if (!g.__modules) g.__modules = {};

g.__modules["async_plugin"] = {
  async doubleAsync(x: number, label: string): Promise<string> {
    const v = await Promise.resolve(x * 2);
    return "async-plugin:" + label + "=" + v;
  },
};
