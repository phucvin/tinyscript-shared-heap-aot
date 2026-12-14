# Push-Pull Hybrid Signals Benchmarks (TinyScript AOT vs. Node.js V8)

Measured on `aarch64-linux` with Node.js `v26.14.0` using [host/bench_signals.mjs](../host/bench_signals.mjs) (`node host/bench_signals.mjs build`).

Both targets run the **exact same** push-pull hybrid signals algorithm ([mods/lib02.ts](../mods/lib02.ts): `CLEAN`/`CHECK`/`DIRTY` propagation, lazy memoized pulls, glitch-free diamond evaluation, early cutoff, dynamic dependency pruning, and `batch` coalescing), with return values cross-checked for exact equality on every benchmark.

---

## 1. WASM Module Sizes (Release / Stripped)

All `--no-link` AOT modules share a single live `tinyscript-runtime-core.wasm` instance:

| Artifact | Role | Raw Size | Gzipped Size |
|---|---|---:|---:|
| `build/mods/lib02.wasm` | Push-pull hybrid signals library (`--module-name lib02`) | 21,411 B (20.9 KiB) | 6,120 B (6.0 KiB) |
| `build/mods/app03.wasm` | Producer app + local invariant suite (`--external lib02`) | 19,343 B (18.9 KiB) | 5,632 B (5.5 KiB) |
| `build/mods/app04.wasm` | Consumer telemetry app (`--external lib02`) | 10,669 B (10.4 KiB) | 3,490 B (3.4 KiB) |
| `build/mods/bench_signals.wasm` | Bundled single-module signals benchmark suite | 28,520 B (27.9 KiB) | 7,909 B (7.7 KiB) |

---

## 2. Performance Benchmarks — In-Module TinyScript AOT vs. Node.js V8

Median of 3 runs after warmup (`bench_signals.wasm` vs. identical JS running natively in Node.js V8):

| Benchmark | Ops | TinyScript AOT (in-module) | Node.js V8 (native JS) | AOT / V8 |
|---|---:|---:|---:|---:|
| **Diamond DAG** (`src → left, right → sum → effect`) | 5,000 writes | 3,279.01 ms (`655.80 µs/op`) | 139.85 ms (`27.97 µs/op`) | **23.45×** |
| **Deep Chain** (`depth=50 → effect`) | 500 writes | 3,159.39 ms (`6,318.78 µs/op`) | 111.17 ms (`222.34 µs/op`) | **28.42×** |
| **Wide Fan-out** (`width=100 → effect`) | 250 writes | 7,466.75 ms (`29,867.00 µs/op`) | 170.38 ms (`681.50 µs/op`) | **43.83×** |
| **Early Cutoff** (`src → parity → 20 computeds → effect`, parity unchanged) | 5,000 writes | 5,545.94 ms (`1,109.19 µs/op`) | 190.17 ms (`38.03 µs/op`) | **29.16×** |
| **Batched Cart** (3 sources → `gross → net → tier` + 2 effects) | 2,000 batches | 1,932.11 ms (`966.06 µs/op`) | 83.21 ms (`41.61 µs/op`) | **23.22×** |

---

## 3. Cross-App Reactive Graph (`app03.wasm → lib02.wasm → app04.wasm`)

Three separately compiled `--linked` WASM modules sharing one live `lib02` reactive runtime (`app03` writes 3 shared signals in `batch(...)`, `lib02` propagates and pulls `app04`'s `gross`/`net`/`tier` computeds and invokes `app04`'s `effect` closures across AOT module boundaries, logging into `netLog`/`tierLog`):

| Benchmark | Ops | TinyScript AOT (cross-app) | Node.js V8 (native JS) | AOT / V8 |
|---|---:|---:|---:|---:|
| **Cross-App Cart** (`app03 → lib02 → app04`) | 500 batches | 543.71 ms (`1,087.42 µs/op`) | 37.17 ms (`74.35 µs/op`) | **14.63×** |

### Key Takeaway on Cross-Module Overhead

Comparing **in-module Batched Cart (`966.06 µs/op`)** against **cross-app Batched Cart (`1,087.42 µs/op`)**, splitting the producer (`app03.wasm`), signals runtime (`lib02.wasm`), and consumer (`app04.wasm`) into three independently compiled AOT modules adds only **+121.36 µs/batch (~12.6%)** — with zero serialization across module boundaries.

---

## 4. Memory Usage Comparison

Measured in isolated Node.js subprocesses (`--expose-gc`) allocating `N` live reactive triples — each triple consisting of 1 `Signal`, 1 `Computed`, and 1 active `Effect` (plus their closure environments and dependency arrays) — retained in an array, followed by `dispose()` + GC:

### Node.js V8 (Native JS)

| Live Triples (`N`) | `heapUsed` Delta | Bytes / Triple (`heapUsed`) | Retained After `dispose()` + GC | Process RSS |
|---:|---:|---:|---:|---:|
| 1,000 | 1,666.8 KiB | **1,707 B/triple** | 71.1 KiB | 53.6 MiB |
| 5,000 | 8,059.9 KiB | **1,651 B/triple** | 83.2 KiB | 64.6 MiB |
| 10,000 | 16,018.7 KiB | **1,640 B/triple** | 95.7 KiB | 85.0 MiB |

- **Marginal `heapUsed`**: **~1.60 KiB / live triple** (`Signal` + `Computed` + `Effect` + closures + `deps`/`subs` arrays).
- **Marginal RSS** (`1k → 10k`, `+9,000` triples): `+31.4 MiB` (**~3.57 KiB / triple** including V8 heap headroom).

### TinyScript Shared-Heap AOT (`tinyscript-runtime-core.wasm` hosted in Node.js)

| Live Triples (`N`) | WASM Linear Memory (`memory.byteLength`) | Process RSS Delta (over post-init) | Total Process RSS |
|---:|---:|---:|---:|
| 1,000 | 276.63 → 276.63 MiB (`0 B` growth) | +24,080.0 KiB (+23.5 MiB) | 89.1 MiB |
| 5,000 | 276.63 → 276.63 MiB (`0 B` growth) | +44,260.0 KiB (+43.2 MiB) | 111.4 MiB |
| 10,000 | 276.63 → 276.63 MiB (`0 B` growth) | +73,696.0 KiB (+72.0 MiB) | 137.6 MiB |

- **Pre-reserved virtual address space**: `tinyscript-runtime-core.wasm` reserves **276.63 MiB** of WASM linear memory up front (no `memory.grow` during the benchmark); physical OS pages are faulted in lazily as the GC heap uses them.
- **Marginal RSS** (`1k → 10k`, `+9,000` triples): `+48.5 MiB` (**~5.52 KiB / triple** in physical RSS, ~1.55× V8's RSS slope).
- **Host double-counting note**: Total RSS in this Node.js harness includes both the Node.js V8 host (~50 MiB) and TinyScript's WASM runtime (~15 MiB post-init). In a native WASM host (Wasmtime, WAMR, browser), the Node.js host RSS is not present.

---

## 5. Analysis: Why V8 Wins Here vs. `fib(40)`

This benchmark directly illustrates the performance split noted in [docs/benchmarks.md](benchmarks.md):

1. **Dynamic polymorphic JS vs. typed numeric compute**:
   - On `fib(40)` ([docs/benchmarks.md](benchmarks.md)), TinyScript AOT is **2.15× faster** than V8 because typed `f64` recursion compiles to bare WASM instructions with zero runtime calls.
   - A signals graph is the opposite workload: nearly every step performs dynamic property reads/writes (`this.deps`, `this.subs`, `dep.version`), polymorphic method calls (`sub.mark(...)`, `dep.updateIfNecessary()`), `Array.prototype` operations (`slice`, `indexOf`, `splice`, `push`, `shift`), closure calls (`this._fn()`), and short-lived array allocations.
   - In TinyScript AOT, each of those dynamic operations calls into `tinyscript-runtime-core.wasm` C runtime intrinsics without inline caches or generational nursery allocation, whereas V8's TurboFan JIT specializes hidden classes, inlines hot methods, and bump-allocates in its young generation (~23–44× faster).
2. **Algorithmic improvement levers for `lib02.ts` in TinyScript**:
   - Replacing per-update `detachDeps` + `deps = []` + `subs.slice()` array churn with an **intrusive doubly-linked dependency list** (as in Preact Signals / Alien Signals) would eliminate most per-write allocations and `indexOf`/`splice` scans in both TinyScript and V8.
   - Using flat typed arrays or integer node IDs for the graph core would allow TinyScript AOT to keep the hot propagation loop in pure WASM instructions, closing much of the gap with V8.

---

## Reproducing

```bash
make build
node host/bench_signals.mjs build
```
