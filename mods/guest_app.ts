import { request, requestAsync } from "tinyscript:host";

export function testSyncLazyLoad(): string {
  const meta: any = request("module.load", ["dynamic_plugin"]);
  const mod = (globalThis as any).__modules["dynamic_plugin"];
  const g1 = mod.greet("guest");
  const box = new mod.Box("b1", 10);
  const len = box.add(20);
  let caught = "none";
  try {
    mod.fail("sync-test");
  } catch (e: any) {
    caught = e.message;
  }
  return JSON.stringify({
    modId: meta.modId,
    g1,
    boxName: box.name,
    boxLen: len,
    isInstance: box instanceof mod.Box,
    caught,
  });
}

export async function testAsyncLazyLoad(): Promise<string> {
  const meta: any = await requestAsync("module.load", ["async_plugin"]);
  const mod = (globalThis as any).__modules["async_plugin"];
  const res = await mod.doubleAsync(21, "lazy");
  return JSON.stringify({ modId: meta.modId, res });
}
