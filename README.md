# tinyscript-shared-heap-aot

Prototype demonstrating **lazy-loaded, separately compiled `--no-link` AOT WebAssembly modules sharing one live `tinyscript-runtime-core.wasm` instance and one JS heap/realm** (based on [TinyScript](https://tinyscript.tinyactors.dev/) v0.1.0).

## How It Works

Instead of modifying TinyScript's WASM emitter (`src/emit.c`), this prototype reuses TinyScript's existing `linked` image subsystem (`src/linked.c`, `TA_LINKED_BASE = 0x60000000..0x7F000000`, `ta_linked_closure_new`, `ta_linked_call`):

- **`patches/core-linked-aot.patch`** (~72 lines against `tinyscript-0.1.0-src`):
  - Adds `ta_linked_register_aot()` to register a precompiled linked image into `state->linked` at its `literal_base` and attach a `ta_linked_instance` to the shared primary realm (`guest_realm = 0`).
  - Adds an `external_linked_call` AOT dispatch hook in `ta_linked_call()` so invoking a closure created in a lazily loaded module runs directly in that module's AOT WASM `tinyscript.call`.
- **`overlay/tools/wasm-runtime/runtime.c`**:
  - Replaces `ta_host`'s single-module state with a 16-slot `ta_host_module` table (`ta_wasm_host_load_module`, `ta_wasm_host_call_slot_for`, `ta_wasm_host_bind_module`, `ta_wasm_host_enter_module`).
  - Switches `ta_host.active` and `state->module` automatically across cross-module closure calls (`ta_host_external_linked_call`).
  - Roots **all** loaded modules' globals and shadow stacks during GC (`ta_host_push_globals` / `ta_host_poll_collect`).
- **`tools/compile-linked.c`**:
  - Minimal host compiler wrapper invoking `ta_compile_resolved()` with `.target = TA_TINYSCRIPT_TARGET_WASM`, `.linked = true`, and a per-module `.literal_base`.
- **`host/shared-realm-host.mjs` & `host/test_multi_aot.mjs`**:
  - Reusable Node.js/browser `SharedRealmHost` and a 3-module shared-heap test (`mods/app.ts`, `mods/math_plugin.ts`, `mods/formatter_plugin.ts`) verified under both normal execution and `ta_wasm_host_stress(1)` (moving GC on every intrinsic call).

## Quickstart

Requirements: `bash`, `curl`, `git` (or `patch`), `cc`, `node` (v22+). Zig 0.14.0 and `tinyscript-0.1.0-src.tar.gz` are downloaded automatically into `vendor/` if not provided via `ZIG` / `PREBUILT_RUNTIME_LIB`.

```bash
bash scripts/build.sh && node host/test_multi_aot.mjs build
# or: make test
```

If you already have Zig and `libtinyscript-runtime.a` locally:

```bash
ZIG=/path/to/zig PREBUILT_RUNTIME_LIB=/path/to/libtinyscript-runtime.a make test
```

## Verified Behavior

1. **Module 0 (`app.wasm`, ~8.9 KB)** creates `{ tag: "from-app", items: [1, 2, 3], total: 0 }` on the shared heap.
2. **Module 1 (`math_plugin.wasm`, ~9.0 KB)** is lazily loaded on demand (~7 ms) into the **same live runtime instance & heap**, mutates `state.items.push(4)` in place (zero serialization), attaches `"enriched-by-math-plugin"`, and returns an AOT JS closure.
3. **Module 0** runs `state.items.map(mod1Closure)` — native `Array.prototype.map` calls directly back into Module 1's AOT WASM closure (`sum = 120`, `callCount = 4`).
4. **Module 2 (`formatter_plugin.wasm`, ~7.5 KB)** is lazily loaded on demand (~6 ms) into the same heap, invokes Module 1's AOT closure directly (`fn(100) === 1005`), and combines string literals from all 3 modules onto `state.formatted`.
5. **Module 0** runs `JSON.stringify(state)` and sees all mutations and strings from all 3 modules — passing both `GC stress=0` and `GC stress=1`.

## Roadmap / Next Steps

- [ ] **Automatic `literal_base` relocation** at load time (removing manual per-module hex bases).
- [ ] **Module unloading (`ta_wasm_host_unload_module`)** to reclaim slot metadata/globals/shadow stack when unreferenced.
- [ ] **Guest-initiated lazy `import()`** via `tinyscript:host` (`request("module.load", [name])`).
- [ ] **CLI flags** (`tinyscript build --target wasm --no-link --linked --literal-base ...`).
