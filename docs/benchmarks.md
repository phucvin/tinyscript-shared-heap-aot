# Benchmarks, Performance Notes, & WASM Module Sizes

Measured on `aarch64-linux` with Node.js `v26.14.0` using [host/bench.mjs](../host/bench.mjs) (`node host/bench.mjs build 40 100000`).

---

## 1. WASM Module Sizes

Because all `--no-link` AOT modules share a single `tinyscript-runtime-core.wasm` instance, each lazily loaded module only contains its own compiled code and literals (~7–15 KB raw, **~3–6 KB gzipped**):

| Artifact | Role | Raw Size | Gzipped Size |
|---|---|---:|---:|
| `build/tinyscript-runtime-core.wasm` | Shared runtime & GC heap (loaded once) | 3,304,000 B (3.15 MiB) | 1,051,523 B (1.00 MiB) |
| `build/mods/app.wasm` | Primary module (`--primary`) | 14,830 B (14.5 KiB) | 6,007 B (5.9 KiB) |
| `build/mods/guest_app.wasm` | Primary module with `tinyscript:host` loader | 13,118 B (12.8 KiB) | 5,409 B (5.3 KiB) |
| `build/mods/lib01.wasm` | Shared ES library (`--linked --module-name lib01`) | 14,172 B (13.8 KiB) | 5,672 B (5.5 KiB) |
| `build/mods/app01.wasm` | Named ES importer (`--linked --external lib01`) | 12,496 B (12.2 KiB) | 4,880 B (4.8 KiB) |
| `build/mods/app02.wasm` | Namespace ES importer (`--linked --external lib01`) | 11,101 B (10.8 KiB) | 4,447 B (4.3 KiB) |
| `build/mods/math_plugin.wasm` | Lazy plugin (closure + array mutation) | 8,905 B (8.7 KiB) | 3,670 B (3.6 KiB) |
| `build/mods/formatter_plugin.wasm` | Lazy plugin (cross-module closure + strings) | 7,359 B (7.2 KiB) | 2,950 B (2.9 KiB) |
| `build/mods/hardening_plugin.wasm` | Lazy plugin (classes, exceptions, async, re-entrancy) | 13,890 B (13.6 KiB) | 5,699 B (5.6 KiB) |
| `build/mods/dynamic_plugin.wasm` | Guest-loaded sync plugin (`Box` class + closures) | 12,079 B (11.8 KiB) | 4,935 B (4.8 KiB) |
| `build/mods/async_plugin.wasm` | Guest-loaded async plugin (`async/await`) | 9,182 B (9.0 KiB) | 3,809 B (3.7 KiB) |

---

## 2. Compute Benchmark — `fib(40)` (`102,334,155`, ~331M recursive calls)

| Target | Time | Result | Relative |
|---|---:|---:|---:|
| `lib01.wasm` direct `fib(40)` | **3,049.54 ms** | `102334155` | 1.00× |
| `app01.wasm` → ES import `lib01.fib(40)` | **3,037.72 ms** | `102334155` | **~1.00× (0 overhead)** |
| Node.js V8 native JS `fib(40)` | **6,543.93 ms** | `102334155` | **2.15× slower** (`AOT/V8 = 0.47×`) |

### Why TinyScript AOT WASM Is Faster Than Node.js V8 Here

Node.js runs *both* benchmarks on V8 — the difference is that TinyScript feeds V8's **WebAssembly TurboFan backend** instead of its **JavaScript TurboFan backend**:

1. **Statically typed unboxed WASM IR (no JS guards or deopts):**
   Because `fib(n: number): number` in [mods/lib01.ts](../mods/lib01.ts) is typed, TinyScript's AOT compiler lowers it directly to a pure WASM function `(param f64) (result f64)` using raw `f64.le`, `f64.sub`, `f64.add`, and direct WASM `call` instructions. Even after V8's TurboFan optimizes JS `jsFib`, it must preserve JS semantics (Smi/int32 overflow guards on every `a + b`, stack/interrupt checks, and deoptimization safepoints across ~331M recursive calls).
2. **Bare-metal C-like calling convention:**
   In V8's WASM backend on `aarch64`, `n` stays in a single hardware FP register (`d0`), recursive calls are direct `bl` instructions with a minimal stack frame, and there is no JS closure/context register, `this` binding, or tagged-value boxing.
3. **Zero runtime-intrinsic crossings in the hot loop:**
   Once `app01` enters `lib01.fib(40)`, all ~331M recursive calls stay 100% inside `lib01.wasm` without touching `tinyscript-runtime-core.wasm`.

### Important Caveat

TinyScript AOT WASM excels on **statically typed numeric compute and self-contained loops** (math, parsers, codecs, recursive kernels). On **heavily dynamic JS** (untyped polymorphic object property access, heavy string churn, GC-intensive allocations, or tight cross-module call loops), V8's JS JIT (inline caches + generational nursery GC) is generally faster because dynamic operations in TinyScript call into `tinyscript-runtime-core.wasm` intrinsics.

---

## 3. Cross-Module Call Boundary Overhead (`100,000` calls)

| Call | Total | Per Call |
|---|---:|---:|
| `app01` local `localAdd(acc, 1)` | 5.98 ms | **59.8 ns/call** |
| `app01` → `lib01.fastAdd(acc, 1)` | 493.17 ms | **4,931.7 ns/call** (+4.87 µs/call) |

Each cross-module call currently routes through `ta_linked_call` → `ta_host_external_linked_call` → `tinyscript.call` (saving/restoring the host frame and active module). Coarse/medium-grained library calls like `fib(40)` pay effectively zero overhead, whereas tight inner loops calling tiny cross-module functions pay ~4.9 µs per boundary crossing.

---

## 4. Startup & Lazy Load Latency

| Step | Time |
|---|---:|
| `tinyscript-runtime-core.wasm` compile + instantiate (once) | 136.45 ms |
| Primary `app.wasm` open + bind | 227.93 ms |
| Lazy `lib01.wasm` (14.2 KB, `base=0x60000000`) | 197.02 ms *(cold)* / ~7–20 ms *(warm)* |
| Lazy `app01.wasm` (12.5 KB, auto-relocated `base=0x60000298`) | 52.60 ms *(cold)* / ~7–11 ms *(warm)* |

## Reproducing

```bash
bash scripts/build.sh
node host/bench.mjs build 40 100000
```
