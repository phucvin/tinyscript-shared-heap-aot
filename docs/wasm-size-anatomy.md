# Anatomy of a TinyScript `--no-link` AOT WASM Module

How big is a minimal JS/TS file compiled with `compile-linked`, and what is actually inside a TinyScript `.wasm` module?

---

## 1. Minimal JS/TS Module Sizes

Because the shared runtime (`tinyscript-runtime-core.wasm`) is loaded once, a minimal JS/TS module has almost no fixed overhead — **~224–458 bytes raw (174–290 bytes gzipped)**:

| Source | Flags | Raw Size | Gzipped | Imports | Function Body |
|---|---|---:|---:|---|---:|
| `export function add(a: number, b: number): number { return a + b; }` | `--primary` | **224 B** | **174 B** | `tinyscript.memory` | 9 B |
| `export function add(a, b) { return a + b; }` (typed or untyped) | `--linked` | **252 B** | **188 B** | `tinyscript.memory`, `tinyscript.exception` | 9 B |
| `export function answer(): number { return 42; }` | `--linked` | **257 B** | **184 B** | `tinyscript.memory`, `tinyscript.exception` | 13 B |
| `export function greet(name: string): string { return "hello " + name; }` | `--linked` | **458 B** | **290 B** | `tinyscript.string_concat`, `memory`, `exception` | 14 B |

---

## 2. Byte-Level Breakdown: Minimal Module (`add.wasm`, 252 B)

For `export function add(a: number, b: number): number { return a + b; }` compiled with `--linked`:

| Section | Size | Share | What's inside |
|---|---:|---:|---|
| `import` | 48 B | 19.0% | `tinyscript.memory` (shared linear memory) + `tinyscript.exception` (JS throw tag) |
| `custom:tinyscript.bc` | 43 B | 17.1% | Register bytecode copy of `add` (Backend A fallback) |
| `export` | 30 B | 11.9% | `tinyscript.globals` (runtime globals pointer setter) + `add` |
| `custom:tinyscript.intrinsics` | 26 B | 10.3% | Bitmask of intrinsic families reachable by this module |
| `custom:tinyscript.shadow` | 23 B | 9.1% | Shadow-stack pointer global index + list of shadow-framed functions |
| `code` | 20 B | 7.9% | 2 functions: `add` (**9 B**) + `tinyscript.globals` (**6 B**) |
| `custom:tinyscript.abi` | 19 B | 7.5% | ABI version & export signature metadata |
| `type` | 17 B | 6.7% | 3 WASM function signatures |
| `global` | 13 B | 5.2% | Shadow pointer + globals-base pointer |
| `function` | 5 B | 2.0% | Function-to-type index table (2 entries) |
| *(WASM header)* | 8 B | 3.2% | `\0asm\x01\x00\x00\x00` |
| **Total** | **252 B** | **100%** | **188 B gzipped** |

---

## 3. Byte-Level Breakdown: Realistic Module (`build/mods/lib01.wasm`, 14,172 B)

[mods/lib01.ts](../mods/lib01.ts) (~35 lines: `add`, `fastAdd`, `fib`, `getCallCount`, `sharedLog`, `class Counter`, plus `--module-name lib01` live getters) compiles to **14,172 B raw (5,672 B gzipped)**:

| Section | Size | Share | What's inside |
|---|---:|---:|---|
| `code` | 4,929 B | 34.8% | 35 WASM functions: user functions, class constructor/methods, generic JS-ABI wrappers, coercion/dispatch helpers, `--module-name` getters, `tinyscript.start`, `tinyscript.call` |
| `custom:tinyscript.bc` | 4,644 B | 32.8% | Full register-bytecode mirror of all 35 functions (Backend A) |
| `import` | 1,123 B | 7.9% | 41 runtime intrinsic imports (`array_new`, `closure_new`, `cell_new`, `value_update`, etc.) |
| `custom:tinyscript.sources` | 1,102 B | 7.8% | Original TypeScript source text (for `Function.prototype.toString()` / diagnostics) |
| `custom:tinyscript.data` | 683 B | 4.8% | UTF-16LE string literals, property names, and shape descriptors |
| `type` | 489 B | 3.5% | 64 WASM type signatures |
| `custom:tinyscript.bc-positions` | 342 B | 2.4% | Bytecode PC → source line/column table |
| `custom:tinyscript.positions` | 324 B | 2.3% | WASM instruction → source line/column table |
| `custom:tinyscript.functions` | 99 B | 0.7% | Callable metadata (kind, arity, name offset, argument reach) |
| `export` | 98 B | 0.7% | `tinyscript.start`, `tinyscript.globals`, `tinyscript.call`, `add`, `getCallCount`, `fib`, `fastAdd` |
| `element` | 87 B | 0.6% | Indirect function table entries for JS closures (`tinyscript.table`) |
| `global` | 64 B | 0.5% | Module bindings, TDZ flags, shadow pointer, globals-base pointer |
| `custom:tinyscript.shadow` | 45 B | 0.3% | Shadow-stack metadata for GC rooting |
| `custom:tinyscript.coercion` | 42 B | 0.3% | JS-to-WASM argument coercion helpers |
| `function` | 38 B | 0.3% | Function-to-type index table (35 entries) |
| `custom:tinyscript.dispatch` | 27 B | 0.2% | Dynamic call dispatch table index |
| `custom:tinyscript.abi` | 22 B | 0.2% | ABI version & export signatures |
| `table` | 6 B | 0.0% | `funcref` table declaration |
| **Total** | **14,172 B** | **100%** | **5,672 B gzipped** |

---

## 4. Key Findings & Size Optimization Levers

1. **Minimal fixed overhead is tiny (~224–252 B):**
   There is no hidden runtime bundled into `--no-link` modules. A pure numeric function is literally a 9-byte WASM body plus ~240 bytes of headers/ABI metadata.
2. **Why real modules jump to ~7–14 KB:**
   Once a module uses closures, classes, objects, or dynamic JS values, TinyScript emits:
   - **Generic JS-ABI wrappers + dispatch/coercion helpers** so closures can be called dynamically with any argument count/types (accounting for most of the 35 functions in `lib01.wasm`).
   - **Shadow-stack prologues/epilogues** around heap-allocating frames so the moving GC can root live locals.
   - **Dual-backend register bytecode (`tinyscript.bc`)** for *every* function, not just suspending functions.
3. **~45% of `lib01.wasm` is optional/strippable for pure AOT deployment:**
   - `tinyscript.bc` (**32.8%**, 4,644 B) is only needed at runtime for suspending functions (`async` / generators via `run_interpreted/N`); synchronous AOT functions execute their WASM `code` section directly.
   - `tinyscript.sources` (**7.8%**, 1,102 B) is only needed for `Function.prototype.toString()`.
   - `tinyscript.positions` + `tinyscript.bc-positions` (**4.7%**, 666 B) are only needed for source-mapped stack traces.
   - Enabled by default in `Makefile` and `scripts/build.sh` via `compile-linked --release` (pass `DEBUG=1 make build` / `DEBUG=1 bash scripts/build.sh` for unstripped debug builds), which strips `tinyscript.sources`, `tinyscript.positions`, `tinyscript.bc-positions`, and drops `tinyscript.bc` whenever a module has no suspending (`async`/generator) or accessor functions.

### Verified `--release` Size Reductions (all 3 test suites pass under `GC stress=0` & `stress=1`)

| Module | Default Raw (Gzip) | `--release` Raw (Gzip) | Raw Reduction |
|---|---:|---:|---:|
| `app.wasm` | 14,830 B (6,007 B) | **8,369 B (3,288 B)** | **-43.6%** |
| `lib01.wasm` | 14,172 B (5,672 B) | **7,542 B (2,895 B)** | **-46.8%** |
| `app01.wasm` | 12,496 B (4,880 B) | **7,457 B (2,805 B)** | **-40.3%** |
| `app02.wasm` | 11,101 B (4,447 B) | **6,559 B (2,558 B)** | **-40.9%** |
| `dynamic_plugin.wasm` | 12,079 B (4,935 B) | **7,131 B (2,783 B)** | **-41.0%** |
| `math_plugin.wasm` | 8,905 B (3,670 B) | **5,247 B (2,165 B)** | **-41.1%** |
| `formatter_plugin.wasm` | 7,359 B (2,950 B) | **4,398 B (1,807 B)** | **-40.2%** |
| `hardening_plugin.wasm` *(has `async`)* | 13,890 B (5,699 B) | **12,024 B (4,875 B)** | **-13.4%** |
| `guest_app.wasm` *(has `async`)* | 13,118 B (5,409 B) | **11,531 B (4,618 B)** | **-12.1%** |
| `async_plugin.wasm` *(has `async`)* | 9,182 B (3,809 B) | **8,533 B (3,441 B)** | **-7.1%** |
