# tinyscript-shared-heap-aot

Prototype demonstrating **lazy-loaded, separately compiled `--no-link` AOT WebAssembly modules sharing one live `tinyscript-runtime-core.wasm` instance and one JS heap/realm** (based on [TinyScript](https://tinyscript.tinyactors.dev/) v0.1.0).

## How It Works

Instead of modifying TinyScript's WASM emitter (`src/emit.c`), this prototype reuses TinyScript's existing `linked` image subsystem (`src/linked.c`, `TA_LINKED_BASE = 0x60000000..0x7F000000`, `ta_linked_closure_new`, `ta_linked_call`):

- **`patches/core-linked-aot.patch`** (against `tinyscript-0.1.0-src`):
  - **`ta_linked_alloc_base()`** allocates free 8-byte-aligned literal ranges in `[0x60000000, 0x7F000000)`, reusing gaps left by unloaded modules.
  - **`ta_wasm_relocate_literals()`** (`src/wasm.c`) performs zero-overhead **in-place literal relocation** across WASM `global` initializers, `code` bodies (`i32.const` and `TA_STRING`-tagged `i64.const`), `tinyscript.layouts`, and `tinyscript.bc` (async/generator register bytecode) — leveraging the constant LEB128 byte width of `[0x60000000, 0x7F000000)`.
  - **`ta_linked_register_aot()` / `ta_linked_unpin_aot()` / `ta_linked_reclaim_aot()`** register, GC-pin, and cleanly reclaim precompiled AOT linked modules in the shared primary realm (`guest_realm = 0`).
  - **`external_linked_call` AOT dispatch hook** in `ta_linked_call()` dispatches both regular calls and **`new` constructor calls** (`site->construct`, keeping `receiver` GC-rooted) directly into the target module's AOT WASM `tinyscript.call`.
- **`overlay/tools/wasm-runtime/runtime.c`**:
  - Replaces `ta_host`'s single-module state with a 16-slot reusable `ta_host_module` table (`ta_wasm_host_load_module`, `ta_wasm_host_unload_module`, `ta_wasm_host_module_base`, `ta_wasm_host_call_slot_for`, `ta_wasm_host_bind_module`, `ta_wasm_host_enter_module`, `ta_wasm_host_begin_nested`/`end_nested`, `ta_wasm_host_gc`).
  - Adds a 64-slot host GC root pin table (`ta_wasm_host_pin` / `ta_wasm_host_unpin`) so host-held JS handles stay rooted across moving GC cycles.
  - Switches `ta_host.active` and `state->module` automatically across re-entrant cross-module calls and exceptions (`ta_host_external_linked_call`).
  - Roots **all** loaded modules' globals, shadow stacks, and host pins during GC (`ta_host_push_globals` / `ta_host_poll_collect`).
- **`tools/compile-linked.c`**:
  - Host compiler CLI supporting `--primary`, `--linked` (default base `0x60000000`, auto-relocated at load time), `--literal-base <hex>`, `--module-name <name>`, `--external <name>`, `--arity <n>`, and `-o <output.wasm>`.
  - Enables standard ES imports (`import { ... } from "./lib01"` and `import * as lib01 from "./lib01"`) across separately compiled `.wasm` modules sharing one live library instance.
- **`host/shared-realm-host.mjs`, `host/test_multi_aot.mjs`, `host/test_full_matrix.mjs`**:
  - Reusable Node.js/browser `SharedRealmHost` with automatic `literal_base` relocation, `unloadModule()`, `pin()`/`unpin()`, and a built-in `tinyscript:host` CBOR service router handling both synchronous `request("module.load", [name])` and asynchronous `requestAsync("module.load", [name])`.

## Quickstart

Requirements: `bash`, `curl`, `git` (or `patch`), `cc`, `node` (v22+). Zig 0.14.0 and `tinyscript-0.1.0-src.tar.gz` are downloaded automatically into `vendor/` if not provided via `ZIG` / `PREBUILT_RUNTIME_LIB`.

```bash
make test          # release (stripped) build by default
DEBUG=1 make test  # unstripped debug build (keeps sources, positions, full tinyscript.bc)
```

If you already have Zig and `libtinyscript-runtime.a` locally:

```bash
ZIG=/path/to/zig PREBUILT_RUNTIME_LIB=/path/to/libtinyscript-runtime.a make test
```

## Verified Behavior (both `GC stress=0` and `GC stress=1`)

1. **Multi-module shared heap (`host/test_multi_aot.mjs`)**:
   - Independently compiled `--linked` modules (`math_plugin.wasm`, `formatter_plugin.wasm`, both compiled at `0x60000000`) are auto-relocated at load time (`0x60000000`, `0x600001a0`), mutate shared objects in place (zero serialization), and execute cross-module closures via `Array.prototype.map` and direct calls.
2. **Hardening & lifecycle matrix (`host/test_full_matrix.mjs`)**:
   - **Automatic `literal_base` relocation** across 3+ independently compiled `--linked` modules.
   - **Re-entrant cross-module calls** (`Mod 0 → Mod 3 → Mod 0 callback → Mod 1 closure`).
   - **Cross-module constructors & `instanceof`** (`new Counter(...)` and custom-return constructors).
   - **Cross-module exceptions** (`throw` inside a lazy module caught by `try/catch` in another module, with clean recovery).
   - **Cross-module `async/await` & Promises** (verifying relocated `tinyscript.bc` constant pools and `ta_wasm_host_drain`).
   - **Guest-initiated lazy loading via `tinyscript:host`** — both synchronous `request("module.load", ["dynamic_plugin"])` and asynchronous `await requestAsync("module.load", ["async_plugin"])`.
   - **Module unloading & slot/range reuse** — safe unloading while a string literal from the unloaded module is still referenced on the heap, followed by full slot & `literal_base` reclamation and 20 sequential load/unload cycles (>16 slots) with zero leaks.
3. **Standard ES `import` across separately compiled modules (`host/test_es_imports.mjs`)**:
   - `lib01.wasm` (`--module-name lib01`), `app01.wasm` (`import { add, Counter, sharedLog, getCallCount } from "./lib01"`), and `app02.wasm` (`import * as lib01 from "./lib01"`) are compiled separately with `--external lib01`.
   - Verified both when preloading `lib01` first and when auto-loading `lib01` on demand from `app01`, with `app01` and `app02` sharing the exact same live `lib01` functions, classes (`instanceof`), and module state.
4. **Shared-heap push-pull hybrid signals across two apps (`host/test_signals.mjs`)**:
   - `lib02.wasm` (`--module-name lib02`) provides a push-pull hybrid signals library (`signal`, `computed`, `effect`, `batch`, `untracked`, `sharedSignal`) with `CLEAN`/`CHECK`/`DIRTY` state propagation, glitch-free diamond evaluation, early cutoff, and dynamic dependency pruning.
   - `app03.wasm` (named imports) and `app04.wasm` (namespace import) are compiled separately with `--external lib02`; mutations and batches in `app03` synchronously drive `app04`'s `computed` derivations and `effect` closures through `lib02` with zero serialization, verified under both preload and auto-load scenarios.

## Documentation, Benchmarks & Module Sizes

- [docs/how-tinyscript-compiles-js-to-wasm.md](docs/how-tinyscript-compiles-js-to-wasm.md) — End-to-end deep dive into TinyScript's JS/TS-to-WASM compilation pipeline (parsing, scope/shape resolution, typed IR, optimizations, dual WASM/register-BC emission, shadow-stack GC rooting, exceptions, and shared-heap linking).
- [docs/benchmarks.md](docs/benchmarks.md) — WASM module sizes (raw & gzipped), `fib(40)` vs. Node.js V8 results, cross-module call boundary overhead, and why typed TinyScript AOT WASM beats V8 on numeric compute.
- [docs/signals-benchmarks.md](docs/signals-benchmarks.md) — Push-pull hybrid signals (`lib02` / `app03` / `app04`) performance and memory benchmarks comparing TinyScript Shared-Heap AOT (in-module & cross-app) against Node.js V8.
- [docs/wasm-size-anatomy.md](docs/wasm-size-anatomy.md) — Byte-level section breakdown of minimal (224–458 B) and realistic (14 KB) `--no-link` WASM modules, what each `tinyscript.*` custom section does, and size-reduction levers.

## Roadmap Status

- [x] **Automatic `literal_base` relocation** at load time (removing manual per-module hex bases).
- [x] **Cross-module hardening** (re-entrancy, exceptions, constructors, `async/await`, host GC root pinning).
- [x] **Guest-initiated lazy loading** via `tinyscript:host` (`request("module.load", [name])` & `requestAsync("module.load", [name])`).
- [x] **Module unloading (`ta_wasm_host_unload_module`)** reclaiming slot metadata, globals, shadow stack, and `literal_base` ranges.
- [x] **CLI flags** (`compile-linked --primary | --linked [--literal-base <hex>] <input.ts> -o <output.wasm>`).
