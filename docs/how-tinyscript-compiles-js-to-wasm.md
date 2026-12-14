# How TinyScript Compiles JavaScript & TypeScript to WebAssembly

A deep dive into TinyScript v0.1.0's end-to-end compilation pipeline — from JS/TS source text to WebAssembly binary (`.wasm`) — and how this repository extends it for lazy-loaded, shared-heap `--no-link` AOT modules.

---

## 1. High-Level Architecture

TinyScript is a **zero-`malloc`, arena-backed, dual-backend AOT compiler** written in C. Given a set of JS/TS source files and a caller-provided workspace arena, it parses directly into immutable concrete syntax trees (CSTs), runs static scope/shape/type-hint analysis, lowers each function into a WASM-shaped typed tree IR, optimizes it, and emits **both**:

1. **Backend B — WebAssembly bytecode (`code` section):** Native AOT WASM instructions executed directly by a WASM engine (V8, Wasmtime, browser, etc.).
2. **Backend A — Register bytecode (`custom:tinyscript.bc`):** Compact 8-byte register-machine instructions executed by TinyScript's runtime interpreter (used for `--target vm` and for suspending functions like `async` / generators that must park and resume frames).

```mermaid
flowchart TD
    SRC["JS / TS Source Files"] --> DISCOVERY["1. Discovery & CommonJS Wrap\n(discovery.c, commonjs.c)"]
    DISCOVERY --> PARSE["2. CST Parsing\n(tinyparse/)"]
    PARSE --> RESOLVE["3. Scope, Binding & Shape Resolution\n(resolve.c, imports.c, hints.c)"]
    RESOLVE --> COLLECT["4. Regex Compilation & Namespaces\n(regexp-compile.c, namespace.c)"]
    COLLECT --> LOWER["5. Bottom-Up Function Lowering\n(compiler.c, lower-tree*.c)"]
    LOWER --> OPT["6. Mid-Level IR Optimization\n(ir-opt.c, ir-rewrite.inc)"]
    OPT --> REP["7. Representation & Box CSE\n(ir.c: ta_ir_represent, ir-opt.c: ta_ir_share_boxes)"]
    REP --> BACKEND_B["8a. Backend B: WASM Emitter\n(ir.c: ta_ir_emit)"]
    REP --> BACKEND_A["8b. Backend A: Register BC Emitter\n(emit-bc.c: ta_ir_emit_bc)"]
    BACKEND_B --> DISPATCH["9. Generic Wrappers, Dispatch & Call Fixups\n(compiler.c, code.c)"]
    BACKEND_A --> DISPATCH
    DISPATCH --> SHADOW["10. Shadow-Stack & Globals Rewrite\n(shadow.c, --target wasm only)"]
    SHADOW --> EMIT["11. WASM Binary Assembly\n(emit.c: ta_emit)"]
    EMIT --> NOLINK["--no-link Slim .wasm\n(imports tinyscript.memory, exception, intrinsics)"]
    EMIT --> MERGE["Optional: WASM Merge\n(wasm-merge.c + tinyscript-runtime-core.wasm)"]
    MERGE --> STANDALONE["Standalone Self-Contained .wasm"]
```

---

## 2. Value Representation & Type Specialization

Understanding TinyScript's value representation explains why typed JS/TS compiles to tight native WASM while untyped/dynamic JS still works with full ECMAScript semantics.

### 2.1 NaN-Boxed Dynamic Values (`TA_DYNAMIC` → WASM `i64`)

Every dynamically typed JS value is carried in a 64-bit integer lane (`i64`) using **negative quiet-NaN boxing** (`src/internal.h`):

- **Numbers (`TA_NUMBER`):** Stored as raw IEEE-754 `f64` bit patterns. Any `uint64_t` whose top 24 bits are **not** `0xfff900` is a `number`. Numerical `NaN`s are canonicalized to `0x7ff8000000000000` on entry so they never collide with tagged values.
- **Non-numbers:** Packed into negative quiet-NaN space with an 8-bit `kind` tag and a 32-bit payload:

```text
63        40 39      32 31                               0
+-----------+----------+----------------------------------+
| 0xfff900  |  kind(8) |           payload (i32)          |
+-----------+----------+----------------------------------+
```

Common `kind` tags (`src/internal.h`):

| Tag Constant | Value | Payload Meaning |
|---|---:|---|
| *(TDZ sentinel)* | `0` | Uninitialized lexical binding (Temporal Dead Zone) |
| `TA_BIGINT` | `1` | Heap handle |
| `TA_NULL` | `2` | `0` |
| `TA_STRING` | `3` | UTF-16 image offset (or negative static/heap handle) |
| `TA_SET` / `TA_MAP` | `4` / `6` | Heap handle |
| `TA_ARRAY` | `7` | Heap handle |
| `TA_SYMBOL` | `10` | Positive heap handle or negative well-known ID |
| `TA_RECORD` | `11` | Ordinary JS object heap handle |
| `TA_NATIVE` | `12` | Built-in function ID |
| `TA_FUNCTION` | `14` | Function table slot / closure handle |
| `TA_NAMESPACE` / `TA_PROXY` | `22` / `23` | Exotic object handle |
| `TA_VOID` (`undefined`) | `0x40` | `0` |
| `TA_BOOLEAN` | `0x7f` | `0` (`false`) or `1` (`true`) |

### 2.2 Unboxed Static Lanes (`ta_wasm_type`)

When a parameter, local, or return type is statically known — either from TypeScript annotations or bottom-up type inference — TinyScript keeps it **unboxed** in a native WASM lane:

| TinyScript Type | WASM Lane | Runtime Cost |
|---|---|---|
| `TA_NUMBER` | `f64` (`0x7c`) | Raw native IEEE-754 register; zero boxing |
| `TA_BOOLEAN` | `i32` (`0x7f`) | Raw `0`/`1` integer |
| `TA_STRING`, `TA_RECORD`, `TA_ARRAY`, `TA_FUNCTION`, `TA_BIGINT`, `TA_SYMBOL`, `TA_NULL`, etc. | `i32` (`0x7f`) | Raw 32-bit handle/offset (tag stripped!) |
| `TA_DYNAMIC` | `i64` (`0x7e`) | Full 64-bit NaN-boxed word |
| `TA_VOID` | empty (`0x40`) | No return value |

For example, `export function add(a: number, b: number): number { return a + b; }` compiles to a **9-byte WASM function body**:
`local.get 0; local.get 1; f64.add; end`.

---

## 3. Step-by-Step Compilation Pipeline

The main entry point is `ta_tinyscript_compile` → `ta_compile_lowered` in `vendor/tinyscript-0.1.0-src/src/compiler.c`.

### Stage 1: Arena Setup & Module Discovery (`compiler.c`, `discovery.c`, `commonjs.c`)

- **Arena memory model:** The compiler never calls `malloc`. All tables, AST/CST nodes, IR nodes, and scratch buffers come from a single caller-supplied `ta_arena`. Resizable tables grow downward from the arena's top (`ta_take_top` / `ta_grow_table`), while linear allocations grow upward from `arena->used`, allowing speculative lowering to roll back `used` without invalidating grown tables.
- **Resumable discovery:** `discovery.c` parses import/export specifiers and supports multi-round host file lookups. CommonJS modules (`commonjs.c`) are transparently wrapped into synthetic ES module shims with source-offset shifts (`ta_source_shift`) so diagnostics and stack traces still point to the original line/column.

### Stage 2: CST Parsing (`tinyparse/`)

- TinyScript embeds its own grammar-driven parser (`tinyparse`), with separate JavaScript and TypeScript grammars compiled into compact tables.
- Parsing produces an immutable **Concrete Syntax Tree (CST)** stored in `ta_tree_trees`. Cursors (`tinyparse_tree_cursor`) walk the tree without mutating it, mapping grammar-specific IDs to unified `ta_grammar_symbol` and `ta_grammar_field` enums (`resolve.h`).

### Stage 3: Single-Pass Name, Scope & Shape Resolution (`resolve.c`, `imports.c`, `hints.c`)

`ta_inventory` performs one walk over each source's CST and builds sorted side tables in the arena (keyed by node start byte for `O(log n)` binary search via `ta_resolve_find`):

- **Scopes & Bindings (`ta_resolved_scope`, `ta_resolved_binding`):** Tracks lexical blocks, `var`/`let`/`const`/parameter/class/import bindings, and computes critical flags:
  - `captured`: referenced by a nested function → must live in a heap-allocated closure **cell** (`TA_INTRINSIC_CELL_NEW`/`READ`/`WRITE`/`INIT`).
  - `assigned`: written by name → if a captured `const` or never-reassigned `let` is read in its declaring function, lowering keeps a typed shadow local (`ta_tree_shadow`) to avoid cell reads!
  - `lifted`: nested function declarations that don't capture outer locals can be lifted to direct top-level definitions.
  - `sees_eval`: marks scopes/functions containing direct `eval(...)`, forcing conservative cell capture.
- **Type Hints (`hints.c`):** TypeScript annotations are not merely stripped — they drive representation specialization:
  - Primitives (`number`, `boolean`, `string`, `bigint`, `void`) and built-in collections (`Array<T>`, `Map`, `Set`, `WeakMap`, `WeakSet`, `WeakRef`, tuples, enums) resolve through non-generic top-level `type` aliases.
  - **Static Object Shapes (`ta_resolved_shape`, `ta_hint_member_field`):** Propagates record layouts from object literals, TypeScript interfaces/type literals, `satisfies`, and `as const` across locals, parameters, array indexing, and `for-of` loops to predict fixed property slot ordinals (`0..31`) at compile time.
- **Intrinsic Families (`program->families`):** Tracks which built-in families (Math, RegExp, Promise, Intl, etc.) are reachable so the runtime can skip initializing unused globals.

### Stage 4: Regex Compilation & Namespace Planning (`regexp-compile.c`, `namespace.c`)

- `ta_collect_regexes` compiles regex literals ahead of time into `tinyscript.regexp` custom-section bytecode (or table-driven matchers for VM targets).
- `ta_collect_namespaces` computes code-unit-sorted export tables for ES module namespace objects (`import * as ns`).

### Stage 5: Bottom-Up Function Lowering (`compiler.c`, `lower-tree*.c`)

`ta_compile_functions` compiles functions in **bottom-up callee dependency order** using an explicit worklist (off the C stack):

1. Before compiling function `F`, any direct callee `G` with inferred parameters/return type is compiled first so `G`'s final scalar signature is known when lowering `F`.
2. **`ta_widen_parameters`:** Before lowering `F`, any unannotated parameter that has a property read (`p.x`, `p[i]`) or is passed to an unknown/dynamic callee is widened back to `TA_DYNAMIC` (`i64`) so callers can pass arbitrary JS objects.
3. **`ta_tree_function` (`lower-tree*.c`):** Lowers the CST into a flat-array **typed tree IR (`ta_ir`)** shaped like structured WebAssembly (`block`, `loop`, `if`/`then`/`else`, `try_table`, `br`, `local.get`/`set`/`tee`, `global.get`/`set`, `call_intrinsic`, `call_definition`, unary/binary ops):
   - Small eligible callees can be inlined directly during lowering (`lower-tree-inline.c`).
   - Captured variables are boxed into heap cells; non-captured locals stay in WASM locals.
   - String literals and property names are interned into `program->data` as UTF-16LE records with an open-addressed hash table (`program->literals`), offset by `program->literal_base`.

### Stage 6: Mid-Level IR Optimization (`ir-opt.c`)

Before either backend emits bytes, every function's `ta_ir` tree passes through `ta_ir_optimize` (`lower-tree.c:1319`):

1. **`ta_ir_rewrite`:** Spec-generated bottom-up algebraic & peephole rewrite rules (`build/ir-rewrite.inc`, generated via XSLT from the IR spec). Folds `i32`/`i64`/`f64` constants, `ToInt32`, `box_number`, `pack_word`, double `i32.eqz`, etc.
2. **`ta_ir_const_prop`:** Constant propagation across locals, followed by `ta_ir_rewrite`.
3. **`ta_ir_dead_stores`:** Eliminates stores to locals that are never read, followed by `ta_ir_rewrite`.
4. **`ta_ir_eliminate_tdz`:** Removes redundant Temporal Dead Zone checks dominated by an earlier check on the same binding.
5. **`ta_ir_trim_dead`:** Trims unreachable trailing instructions after unconditional transfers (`return`, `br`, `throw`).
6. **`ta_ir_fall_through`:** Simplifies redundant trailing branches/blocks.
7. **`ta_ir_rotate_loops`:** Rotates `while (cond) { body }` into guarded `if (cond) do { body } while (cond)` to remove an unconditional branch from every iteration.
8. Final **`ta_ir_rewrite`** cleanup pass.

### Stage 7: Representation Pass & Dominator-Scoped Box CSE (`ir.c`, `ir-opt.c`)

1. **`ta_ir_represent` (`ir.c`):** Walks the IR and inserts explicit boxing, unboxing, and type-conversion fragments wherever a child node's type differs from what its parent expects (e.g., boxing an `f64` to NaN-boxed `i64` before storing into a dynamic object property, or unboxing `i64` to `f64` for typed arithmetic).
2. **`ta_ir_rewrite`:** Runs again immediately after `ta_ir_represent` so newly exposed pairs like `unbox(box(x))` or `box(f64.const)` fold away completely.
3. **`ta_ir_share_boxes` (`ir-opt.c`):** Performs dominator-scoped Common Subexpression Elimination (value numbering) over pure expressions reading locals (boxes, unboxes, scalar arithmetic, and module initialized-flag checks), caching repeated results into temporary locals across control-flow blocks and invalidating entries when a local is written or a loop is entered.

### Stage 8: Dual-Backend Code Generation (`ir.c`, `emit-bc.c`)

`ta_ir_emit_code` emits the optimized IR tree into **two** representations:

#### Backend B: WebAssembly Bytecode (`ta_ir_emit` in `ir.c`)
- Table-driven emitter: each `ta_ir_kind` has a sequence of emit steps (`TA_IR_STEP_OPCODE`, `TA_IR_STEP_BLOCK_TYPE`, `TA_IR_STEP_CALL_INTRINSIC`, etc.) generated from the IR spec.
- Emits structured WASM instructions directly into `program->code`.
- Direct calls to user functions and runtime intrinsics reserve a **2-byte LEB128 placeholder** recorded in `program->calls`, patched later once `intrinsic_count` and generated helpers are finalized (giving a limit of `2^14 = 16,384` call targets per module).

#### Backend A: Register Bytecode (`ta_ir_emit_bc` in `emit-bc.c`)
- Walks the exact same `ta_ir` tree directly into fixed-width **8-byte `ta_bc_op` register instructions** (up to 255 fast 8-bit registers + wide locals + deduplicated 64-bit constant pool + `try_table` handler table).
- Stored in the `custom:tinyscript.bc` section.
- **Why emit both?** Standard WebAssembly cannot yet suspend and resume call stacks natively. Therefore, in `--target wasm` mode, **synchronous functions** run natively as WASM (Backend B), while **suspending functions** (`async`, generators, top-level `await`) have their WASM body replaced in `emit.c` (`ta_interpreted_body`) with a tiny stub that calls `run_interpreted/N(fn_index, args...)` via `call_indirect`, executing their `tinyscript.bc` register bytecode on the runtime's parkable VM stack!

### Stage 9: Module Initializers, Generic Wrappers & Dispatchers (`compiler.c`, `code.c`)

- **`ta_compile_initializers`:** Emits `tinyscript.start` to run module top-level code, set up hoisted function bindings, manage TDZ flags, and drive top-level `await` if present.
- **`ta_build_dispatch` & drivers:** Any JS function that may be called dynamically (closures, callbacks, exported functions, class methods) gets a **generic JS-ABI wrapper** placed in the module's `funcref` table (`tinyscript.table`), plus shared dispatch/construct/coercion helpers so dynamic calls (`fn(...args)`, `new Ctor(...args)`) work with arbitrary argument counts and types.
- **Call fixups:** Patches all 2-byte LEB128 call targets in `program->calls` and links Backend A direct calls via `ta_bc_link`.

### Stage 10: Shadow-Stack & Shared-Globals Rewrite (`shadow.c` — `--target wasm` only)

When compiling for `--target wasm` (native WASM execution alongside `tinyscript-runtime-core.wasm`), the moving GC inside the runtime cannot inspect the WASM engine's native stack or WASM locals. `shadow.c` solves this with a whole-module bytecode rewrite pass during `ta_emit`:

1. **Reachability analysis (`ta_shadow_calls_of`):** Computes `may_collect[fn]` — the transitive closure of functions that call any runtime import or `call_indirect`. Pure numeric functions like `add` or `fib` do **not** touch the runtime and are **never rewritten** (zero GC overhead!).
2. **Shadow-stack instrumentation (`ta_shadow_rewrite`):** For every function with `may_collect[fn] == true`:
   - Allocates a frame of 8-byte slots in shared linear memory at the module's shadow pointer.
   - Spills live `i64`/`i32` parameters on entry, locals after `local.set`/`local.tee`, and live operand-stack values below any potentially-collecting call.
   - Restores the shadow pointer on normal return and at every `try_table` catch landing.
3. **Shared mutable globals:** Rewrites `global.get`/`global.set` of mutable module bindings into linear-memory loads/stores relative to the `tinyscript.globals` base pointer so both Backend B (native WASM) and Backend A (interpreter) see the exact same live module variables.

### Stage 11: WASM Binary Assembly (`emit.c: ta_emit`)

`ta_emit` writes a valid WebAssembly binary containing:
- **Standard WASM sections:** `type`, `import`, `function`, `table` (`funcref`), `global`, `export`, `element`, `code` (and `memory`/`tag`/`start`/`data` for non-host targets).
- **WASM-host ABI exports (`--target wasm`):**
  - `tinyscript.globals(addr: i32)`: binds the module's realm-globals & shadow-stack base address.
  - `tinyscript.call(slot: i32, window: i32) -> i32`: bridge allowing the runtime to invoke any guest closure in `tinyscript.table` natively, catching any thrown `tinyscript.exception` and returning `1` on throw / `0` on return.
  - `tinyscript.start`: module top-level initializer.
- **Exception Handling (`throw.s` + `try_table`):** Uses WebAssembly Exception Handling (`tag` `tinyscript.exception` carrying an `i64` NaN-boxed value). Guest `throw` emits WASM `throw 0`; runtime C code throws via a tiny WASM assembly helper (`ta_wasm_throw` in `tools/wasm-runtime/throw.s`) that resets LLVM's C `__stack_pointer` before executing `throw exception`. Guest `try/catch` uses WASM `try_table`.
- **`tinyscript.*` custom sections:**
  - `tinyscript.abi` — ABI version and export signatures.
  - `tinyscript.data` — UTF-16LE string literals and property names.
  - `tinyscript.functions` — Callable metadata (kind, arity, name offset).
  - `tinyscript.layouts` — Pre-computed static object shape descriptors.
  - `tinyscript.shadow` — Shadow-stack global index and list of rewritten functions.
  - `tinyscript.interpreted` — `run_interpreted/N` table slots for suspending functions.
  - `tinyscript.bc` — Backend A register bytecode.
  - `tinyscript.intrinsics`, `tinyscript.dispatch`, `tinyscript.coercion`, `tinyscript.regexp`, `tinyscript.namespace`.
  - Optional debug metadata: `tinyscript.sources`, `tinyscript.positions`, `tinyscript.bc-positions`, `name`.

*(See [wasm-size-anatomy.md](wasm-size-anatomy.md) for a byte-level breakdown of every section.)*

### Stage 12: Standalone Merge vs. `--no-link` Shared-Heap AOT

At the end of compilation, TinyScript supports two deployment modes:

| Mode | How It Works | Typical Size |
|---|---|---|
| **Standalone (`wasm-merge.c`)** | Merges the compiled guest `.wasm` and `tinyscript-runtime-core.wasm` into a single `.wasm` without an external linker: dead-strips unreachable runtime functions, rewrites all type/function/table/global/tag indices, and embeds the guest metadata in `custom:tinyscript.module`. | Runtime + guest (~hundreds of KB) |
| **`--no-link` / Shared-Heap AOT (`compile-linked`)** | Keeps the guest `.wasm` separate (~224 B–14 KB raw, ~174 B–5 KB gzipped). Imports `tinyscript.memory`, `tinyscript.exception`, and only the runtime intrinsics it actually calls from one shared `tinyscript-runtime-core.wasm` instance. | **224 B – 14 KB** per module |

---

## 4. How `tinyscript-shared-heap-aot` Extends This for Multi-Module AOT

Stock TinyScript's `--target wasm` host (`tools/wasm-runtime/runtime.c`) assumes a single guest module. This repository extends it without modifying `emit.c` by reusing TinyScript's `linked` image subsystem (`TA_LINKED_BASE = 0x60000000..0x7F000000`):

1. **Compile-time (`tools/compile-linked.c`):**
   - Compiles each `.ts`/`.js` module with `--linked` (`literal_base = 0x60000000`).
   - Supports `--module-name <name>` and `--external <name>` so standard ES `import` statements resolve against a live shared-realm module registry (`globalThis.__modules`).
   - Supports `--release` stripping of optional debug sections (`tinyscript.sources`, `tinyscript.positions`, `tinyscript.bc-positions`) and non-suspending `tinyscript.bc` entries (~40–47% smaller).
2. **Load-time in-place relocation (`patches/core-linked-aot.patch`):**
   - `ta_linked_alloc_base()` allocates a free 8-byte-aligned literal range in `[0x60000000, 0x7F000000)`.
   - `ta_wasm_relocate_literals()` patches literal offsets **in place** across WASM `global` initializers, `code` bodies (`i32.const` and `TA_STRING`-tagged `i64.const`), `tinyscript.layouts`, and `tinyscript.bc` — taking advantage of the fact that every address in `[0x60000000, 0x7F000000)` has a constant LEB128 byte width.
3. **Multi-module shared-heap runtime (`overlay/tools/wasm-runtime/runtime.c`):**
   - Maintains a 16-slot reusable module table sharing one linear memory, one GC heap, and one JS realm.
   - Roots all loaded modules' globals, shadow stacks, and host pins during moving GC cycles.
   - Switches active module context across re-entrant cross-module calls, constructors, exceptions, and `async/await` continuations, and supports full module unloading with slot and `literal_base` range reuse.

---

## 5. Real JS/TS → WASM / WAT Examples

Every WAT listing below was produced directly by compiling the shown TypeScript/JavaScript source with `build/compile-linked --linked --release` (`--target wasm --no-link`, `literal_base=0x60000000`) and disassembling the emitted `.wasm` binary.

### Overview of Compiled Sizes

| # | Feature | Source Pattern | Stripped `.wasm` | Function Body | Shadow Stack? | Runtime Imports |
|---|---|---|---:|---:|:---:|---|
| 1 | Typed numeric math | `(a: number, b: number) => a + b` | **209 B** | 9 B | No | *(none)* |
| 2 | Dynamic / untyped `+` | `(a: any, b: any) => a + b` | **251 B** | 10 B | No | `value_add` |
| 3 | Loops & loop rotation | `for (let i = 1; i <= n; i++) s += i` | **276 B** | 75 B | No | *(none)* |
| 4 | Template literals | `` `Hello, ${name}!` `` | **320 B** | 37 B | No | `string_join_3` |
| 5 | Typed objects & shapes | `interface Point { x: number; y: number }` | **737 B** | 132 B / 143 B | Yes | `object_literal`, `shape_read`, … |
| 6 | Arrays & indexing | `arr: number[]` + `arr.length` / `arr[i]` | **488 B** | 151 B | Yes | `array_length`, `array_read`, `value_add` |
| 7 | Closures & captures | `let n = start; return () => ++n;` | **4,627 B** | 96 B / 98 B | Yes | `cell_new`, `closure_new`, `value_update`, … |
| 8 | ES6 Classes | `class Counter { count; constructor; inc() }` | **5,227 B** | 235 B / 198 B / 120 B | Yes | `field_register`, `class_method`, … |
| 9 | Exceptions (`try`/`catch`) | `try { if (b===0) throw "div0"; … } catch` | **301 B** | 65 B | No | *(none — native WASM `try_table`/`throw`)* |
| 10 | `async` / `await` | `async function fetchDouble(p) { await p; }` | **7,227 B** | 11 B stub + 2,739 B BC | — | `run_interpreted/1` via `call_indirect` |

*(Every `--linked` module also imports `tinyscript.memory` and `tinyscript.exception`, and exports `tinyscript.globals` to receive its realm-globals / shadow-stack base pointer.)*

---

### Example 1: Typed Numeric Function (`number` → unboxed `f64`)

```ts
export function add(a: number, b: number): number {
  return a + b;
}
```

Compiled WAT (`209 B` total):

```wat
(module ;; 209 bytes
  (import "tinyscript" "memory" (memory 0))
  (import "tinyscript" "exception" (tag (param i64)))
  (func $add (export "add") (param f64 f64) (result f64) ;; body 9 bytes
    local.get 0
    local.get 1
    f64.add
    return
    unreachable
  )
  (func $tinyscript.globals (export "tinyscript.globals") (param i32) ;; body 6 bytes
    local.get 0
    global.set 1
  )
)
```

**What to notice:** Zero boxing, zero runtime function imports, zero GC shadow stack. `number` parameters and return values map directly to raw WASM `f64` registers.

---

### Example 2: Dynamic / Untyped Addition (`any` → NaN-boxed `i64`)

```ts
export function addDynamic(a: any, b: any): any {
  return a + b;
}
```

Compiled WAT (`251 B` total):

```wat
(module ;; 251 bytes
  (import "tinyscript" "value_add" (func $tinyscript.value_add (param i64 i64) (result i64)))
  (import "tinyscript" "memory" (memory 0))
  (import "tinyscript" "exception" (tag (param i64)))
  (func $addDynamic (export "addDynamic") (param i64 i64) (result i64) ;; body 10 bytes
    local.get 0
    local.get 1
    call $tinyscript.value_add
    return
    unreachable
  )
)
```

**What to notice:** Because `+` on `any` can concatenate strings, add numbers, add BigInts, or invoke `valueOf`/`toString`, both parameters stay in NaN-boxed `i64` lanes and dispatch to `$tinyscript.value_add`. No shadow frame is emitted because no values remain live across the call.

---

### Example 3: Loops & Loop Rotation (`for` → guarded `if` + `loop` + `br_if`)

```ts
export function sumTo(n: number): number {
  let s = 0;
  for (let i = 1; i <= n; i++) {
    s += i;
  }
  return s;
}
```

Compiled WAT (`276 B` total):

```wat
(func $sumTo (export "sumTo") (param f64) (result f64) ;; body 75 bytes
  (local f64 f64)        ;; local 1 = s, local 2 = i
  f64.const 0
  local.set 1
  f64.const 1
  local.set 2
  block
    local.get 2
    local.get 0
    f64.le               ;; guard: if (i <= n)
    if
      loop               ;; rotated loop: condition checked at bottom
        block
          local.get 1
          local.get 2
          f64.add
          local.set 1    ;; s += i
        end
        local.get 2
        f64.const 1
        f64.add
        local.set 2      ;; i++
        local.get 2
        local.get 0
        f64.le
        br_if 0          ;; single conditional back-edge!
      end
    end
  end
  local.get 1
  return
  unreachable
)
```

**What to notice:** `ta_ir_rotate_loops` transforms the `for` loop into a guarded `if` wrapping a `do-while`-style `loop` with a single conditional `br_if 0` at the bottom. Everything stays in `f64` locals with zero runtime calls.

---

### Example 4: Strings & Template Literals (Interned UTF-16LE + `string_join_3`)

```ts
export function greet(name: string): string {
  return `Hello, ${name}!`;
}
```

Compiled WAT (`320 B` total):

```wat
(module ;; 320 bytes
  (import "tinyscript" "string_join_3" (func $tinyscript.string_join_3 (param i64 i64 i64) (result i32)))
  (import "tinyscript" "memory" (memory 0))
  (import "tinyscript" "exception" (tag (param i64)))
  ;; custom section "tinyscript.data" (42 bytes: UTF-16LE "Hello, " at +0x00, "!" at +0x12)
  (func $greet (export "greet") (param i32) (result i32) ;; body 37 bytes
    i64.const 0xfff9000360000000 ;; TA_STRING(0x03) | literal_base + 0x00 ("Hello, ")
    local.get 0
    i64.extend_i32_u
    i64.const 0xfff9000300000000 ;; box unboxed string handle i32 -> TA_STRING i64
    i64.or
    i64.const 0xfff9000360000012 ;; TA_STRING(0x03) | literal_base + 0x12 ("!")
    call $tinyscript.string_join_3
    return
    unreachable
  )
)
```

**What to notice:**
- `name: string` and the return value are **unboxed `i32` string handles**.
- The template literal fuses into a single `string_join_3` intrinsic call instead of two binary concatenations.
- The literal offsets `0x60000000` and `0x60000012` live inside `TA_STRING`-tagged `i64.const` immediates, which `ta_wasm_relocate_literals()` patches in place at load time.

---

### Example 5: Typed Object Literals & Static Shapes (`shape_read` + Shadow Stack)

```ts
interface Point { x: number; y: number }

export function makePoint(x: number, y: number): Point {
  return { x, y };
}

export function distSq(p: Point): number {
  return p.x * p.x + p.y * p.y;
}
```

Compiled WAT (`737 B` total, showing `distSq`):

```wat
(func $distSq (export "distSq") (param i64) (result i64) ;; body 143 bytes
  (local i32 i64 i32 f64) ;; shadow-stack rewrite added 4 extra locals (local 1 = saved sp)
  ;; --- Shadow-stack prologue: reserve 24 bytes (3 x 8-byte GC root slots) ---
  global.get 1
  i32.load
  local.set 1
  global.get 1
  local.get 1
  i32.const 24
  i32.add
  i32.store
  ;; Root param p (local 0) at slot 0
  local.get 1
  local.get 0
  i64.store
  ;; p.x via static shape hint: key="x" (0x60000000), predicted slot ordinal = 0
  local.get 0
  i32.const 0x60000000
  i32.const 0
  call $tinyscript.shape_read
  local.set 2
  local.get 1
  local.get 2
  i64.store offset=8     ;; root intermediate p.x across second shape_read
  local.get 2
  local.get 0
  i32.const 0x60000000
  i32.const 0
  call $tinyscript.shape_read
  i32.const 162          ;; opcode 0xa2 = f64.mul
  call $tinyscript.value_arithmetic
  local.set 2
  local.get 1
  local.get 2
  i64.store offset=8     ;; root (p.x * p.x)
  local.get 2
  ;; p.y via static shape hint: key="y" (0x60000006), predicted slot ordinal = 1
  local.get 0
  i32.const 0x60000006
  i32.const 1
  call $tinyscript.shape_read
  local.set 2
  local.get 1
  local.get 2
  i64.store offset=16
  local.get 2
  local.get 0
  i32.const 0x60000006
  i32.const 1
  call $tinyscript.shape_read
  i32.const 162
  call $tinyscript.value_arithmetic
  call $tinyscript.value_add
  ;; --- Shadow-stack epilogue: restore sp ---
  global.get 1
  local.get 1
  i32.store
  return
  unreachable
)
```

**What to notice:**
- `hints.c` propagated `interface Point` into `distSq`, emitting `shape_read(p, key, slot_ordinal)` with predicted ordinals `0` (`.x`) and `1` (`.y`) for O(1) inline-cached property lookup.
- `shadow.c` automatically inserted the 24-byte shadow-stack frame because `shape_read` / `value_arithmetic` can trigger GC, spilling `p` and live intermediates into shared linear memory so the moving GC can update them.
- `makePoint` similarly allocates a record via `object_literal`, defines `"x"` and `"y"` via `object_define`, and tags the resulting handle with `0xfff9000b00000000` (`TA_RECORD`).

---

### Example 6: Arrays & Indexing (`number[]` → unboxed `i32` array handle)

```ts
export function sumArray(arr: number[]): number {
  let s = 0;
  for (let i = 0; i < arr.length; i++) {
    s += arr[i];
  }
  return s;
}
```

Compiled WAT (`488 B` total):

```wat
(func $sumArray (export "sumArray") (param i32) (result i64) ;; body 151 bytes
  (local i64 f64 i32 i64 i32 f64)
  ;; Shadow-stack prologue (24 bytes): root arr (local 0) at offset 8, s (local 1) at offset 0
  global.get 1
  i32.load
  local.set 3
  global.get 1
  local.get 3
  i32.const 24
  i32.add
  i32.store
  local.get 3
  local.get 0
  i64.extend_i32_u
  i64.store offset=8
  i64.const 0x0          ;; s = 0.0 (IEEE-754 bits for 0.0)
  local.set 1
  local.get 3
  local.get 1
  i64.store
  f64.const 0            ;; i = 0
  local.set 2
  block
    local.get 2
    local.get 0
    call $tinyscript.array_length
    f64.lt
    if
      loop
        block
          local.get 1
          local.set 4
          local.get 3
          local.get 4
          i64.store offset=16
          local.get 4
          local.get 0
          local.get 2
          call $tinyscript.array_read
          call $tinyscript.value_add
          local.set 1
          local.get 3
          local.get 1
          i64.store
        end
        local.get 2
        f64.const 1
        f64.add
        local.set 2
        local.get 2
        local.get 0
        call $tinyscript.array_length
        f64.lt
        br_if 0
      end
    end
  end
  local.get 1
  global.get 1
  local.get 3
  i32.store
  return
  unreachable
)
```

**What to notice:** `arr: number[]` is passed as an unboxed `i32` array handle (`TA_ARRAY`), `arr.length` lowers to `array_length(arr) -> f64`, and `arr[i]` lowers to `array_read(arr, i) -> i64` inside a rotated loop.

---

### Example 7: Closures & Captured Variables (`cell_new` + `closure_new` + `funcref` Table)

```ts
export function makeCounter(start: number) {
  let n = start;
  return () => ++n;
}
```

Compiled WAT (`4,627 B` total — showing `makeCounter` and the inner arrow `$f28`):

```wat
(table 8 funcref) ;; slot 7 holds the inner arrow's generic JS-ABI entry ($f28)

(func $makeCounter (export "makeCounter") (param f64) (result i32) ;; body 96 bytes
  (local i32 i32 i64 i32 f64)
  ;; ... shadow-stack prologue (16 bytes) ...
  i64.const 0xfff9000000000000 ;; TDZ sentinel (kind=0x00)
  call $tinyscript.cell_new    ;; allocate heap cell for captured `let n`
  local.set 1
  ;; ... root cell handle ...
  local.get 1
  local.get 0
  call $tinyscript.value_number
  call $tinyscript.cell_init   ;; initialize cell with boxed `start` (leaves TDZ)
  i32.const 7                  ;; funcref table slot 7 = inner arrow
  i32.const 1                  ;; 1 captured cell
  call $tinyscript.closure_new
  local.get 1
  call $tinyscript.closure_capture
  ;; ... shadow-stack epilogue ...
  return
)

;; Inner arrow `() => ++n` (generic 8-lane JS-ABI: this, arg0..arg3, callee, new.target, argc)
(func $f28 (param i64 i64 i64 i64 i64 i64 i64 i32) (result i64) ;; body 98 bytes
  (local i32 i64 i32 i64 i32 f64)
  ;; ... shadow-stack prologue (24 bytes) ...
  local.get 5                  ;; param 5 = callee closure object
  i32.const 0                  ;; capture index 0 (`n`)
  call $tinyscript.closure_cell
  local.set 8                  ;; local 8 = cell handle
  ;; ...
  local.get 8
  local.get 8
  call $tinyscript.cell_read
  i32.const 1                  ;; +1 update
  call $tinyscript.value_update
  local.tee 9
  ;; ... root updated value ...
  call $tinyscript.cell_write  ;; store ++n back into the shared cell
  local.get 9
  ;; ... shadow-stack epilogue ...
  return
)
```

**What to notice:**
- `resolve.c` detects that `n` is `captured`, so `makeCounter` allocates a heap `cell` via `cell_new` / `cell_init` and attaches it to the closure via `closure_new` / `closure_capture`.
- Introducing a closure activates the module's `funcref` table, generic JS-ABI dispatchers, and `tinyscript.call` export (explaining the jump from ~400 B to ~4.6 KB).

---

### Example 8: ES6 Classes (`tinyscript.start` + Constructor `new.target` Guard + Method)

```ts
export class Counter {
  count: number;
  constructor(n: number) {
    this.count = n;
  }
  inc(): number {
    this.count += 1;
    return this.count;
  }
}
```

Compiled WAT (`5,227 B` total — showing key excerpts of `tinyscript.start`, constructor `$f30`, and `inc` `$f31`):

```wat
;; 1. Module initializer: builds class Counter, attaches fields & prototype methods, stores in realm globals
(func $tinyscript.start (export "tinyscript.start") ;; body 235 bytes
  ;; ... allocate field table array & cell ...
  i32.const 7                         ;; table slot 7 = constructor ($f30)
  i32.const 1
  call $tinyscript.closure_new
  local.get 1
  call $tinyscript.closure_capture
  local.set 2                         ;; local 2 = Counter constructor handle
  ;; Register instance field `count` (key 0x60000000)
  local.get 2
  i64.const 0xfff9000360000000        ;; "count"
  i32.const 0
  local.get 0
  i32.const 0
  call $tinyscript.field_register
  ;; Attach prototype method `inc` (key 0x6000000e, table slot 8 = $f31)
  local.get 2
  i64.const 0xfff900036000000e        ;; "inc"
  i32.const 8
  i32.const 0
  call $tinyscript.closure_new
  i32.const 0                         ;; instance method flags
  call $tinyscript.class_method
  ;; Tag as TA_FUNCTION (0x0e), write to shared realm global 0, set TDZ flag at offset 8
  i64.extend_i32_u
  i64.const 0xfff9000e00000000
  i64.or
  local.set 5
  global.get 3
  local.get 5
  i64.store                           ;; realm_globals[0] = Counter
  i32.const 1
  f64.convert_i32_s
  global.get 3
  f64.store offset=8                  ;; TDZ flag = initialized
)

;; 2. Constructor enforces ES6 `new` requirement (param 6 = new.target)
(func $f30 (param i64 i64 i64 i64 i64 i64 i64 i32) (result i64) ;; body 198 bytes
  ;; ...
  local.get 6                         ;; new.target
  i64.const 0xfff9004000000000        ;; undefined (TA_VOID = 0x40)
  i64.eq
  if
    i32.const 6                       ;; TypeError
    i64.const 0xfff900036000002a      ;; error message string
    i64.const 0xfff9004000000000
    call $tinyscript.error_new
    i64.extend_i32_u
    i64.const 0xfff9000b00000000      ;; TA_RECORD
    i64.or
    throw 0                           ;; native WASM throw!
  end
  ;; ... define field `count`, write `this.count = n`, return undefined ...
)

;; 3. Prototype method `inc()` (param 0 = this)
(func $f31 (param i64 i64 i64 i64 i64 i64 i64 i32) (result i64) ;; body 120 bytes
  ;; ...
  local.get 0                         ;; this
  i64.const 0xfff9000360000000        ;; "count"
  call $tinyscript.property_read
  i64.const 0x3ff0000000000000        ;; compile-time NaN-boxed 1.0 (f64 bits!)
  call $tinyscript.value_add
  call $tinyscript.property_write
  drop
  local.get 0
  i32.const 0x60000000                ;; "count"
  call $tinyscript.value_read_field
  ;; ...
  return
)
```

**What to notice:** Even `1` in `this.count += 1` is pre-boxed at compile time (`ta_ir_fold_box_number`) into the raw IEEE-754 `i64.const 0x3ff0000000000000` constant.

---

### Example 9: Exceptions (`try` / `catch` / `throw` → Native WASM `try_table` + `throw`)

```ts
export function safeDiv(a: number, b: number): number {
  try {
    if (b === 0) throw "div0";
    return a / b;
  } catch (e) {
    return -1;
  }
}
```

Compiled WAT (`301 B` total):

```wat
(module ;; 301 bytes
  (import "tinyscript" "memory" (memory 0))
  (import "tinyscript" "exception" (tag (param i64)))
  ;; custom section "tinyscript.data" (30 bytes: UTF-16LE "div0" at +0x00)
  (func $safeDiv (export "safeDiv") (param f64 f64) (result f64) ;; body 65 bytes
    (local i64 i64)
    block
      block (result i64)
        try_table (catch 0 0)        ;; catch tag 0 (tinyscript.exception) -> branch to label 0 with i64
          local.get 1
          f64.const 0
          f64.eq
          if
            i64.const 0xfff9000360000000 ;; TA_STRING | literal_base + 0x00 ("div0")
            throw 0
          end
          local.get 0
          local.get 1
          f64.div
          return
        end
        br 1
      end
      local.set 2                    ;; e = caught i64 value
      f64.const -1
      return
    end
    unreachable
    unreachable
  )
)
```

**What to notice:** Zero runtime function imports and zero shadow stack! JavaScript `try`/`catch`/`throw` compiles 1-to-1 onto WebAssembly Exception Handling (`try_table` + `throw`) carrying the NaN-boxed `i64` thrown value directly in the exception payload.

---

### Example 10: `async` / `await` (Dual-Backend Delegation to `run_interpreted/N`)

```ts
export async function fetchDouble(p: any): Promise<number> {
  const v = await p;
  return v * 2;
}
```

Compiled WAT (`7,227 B` total — showing `fetchDouble`):

```wat
(module ;; 7227 bytes
  ;; custom section "tinyscript.interpreted" (32 bytes)
  ;; custom section "tinyscript.bc" (2739 bytes — Backend A register bytecode!)
  (import "tinyscript" "async_start" (func $tinyscript.async_start (param i64) (result i32)))
  (import "tinyscript" "generator_yield" (func $tinyscript.generator_yield (param i32 i64) (result i64)))
  (import "tinyscript" "resume_kind" (func $tinyscript.resume_kind (result i32)))
  (import "tinyscript" "generator_return" (func $tinyscript.generator_return (param i32 i64) (result i64)))
  ;; ...
  (table 9 funcref) ;; slot 7 is populated at load time with runtime's run_interpreted/1

  (func $fetchDouble (export "fetchDouble") (param i64) (result i64) ;; body 11 bytes
    i32.const 25                ;; function index 25 in tinyscript.bc
    local.get 0                 ;; argument p (NaN-boxed i64)
    i32.const 7                 ;; table slot 7 = run_interpreted/1
    call_indirect (type 37)     ;; executes Backend A register bytecode on parkable VM stack!
  )
)
```

**What to notice:** Because WASM stacks cannot suspend at `await`, `emit.c` (`ta_interpreted_body`) replaces `fetchDouble`'s WASM body with an **11-byte trampoline** that calls `run_interpreted/1(25, p)`. The runtime executes function 25 from `custom:tinyscript.bc` on its own parkable frame stack, suspending at `await p` (`generator_yield`) and resuming automatically when the Promise settles.

---

## 6. Runtime Intrinsics Reference (All 263 `$tinyscript.*` Functions)

### Where They Live

Every `$tinyscript.*` import in a compiled guest `.wasm` module is provided by `tinyscript-runtime-core.wasm` through four places in the codebase:

1. **Master Intrinsic Registry (`ta_intrinsics[]`):** `vendor/tinyscript-0.1.0-src/generated/instructions.inc` — defines each intrinsic's name, WASM signature, and coercion hints.
2. **WASM Export Wrapper Generator:** `vendor/tinyscript-0.1.0-src/tools/wasm-runtime/generate.c` → generates `build/wasm32/wasm-runtime-exports.inc` with `__attribute__((export_name("...")))` wrappers for all **263** guest-callable intrinsics (skipping ~94 privileged built-in-only intrinsics).
3. **27 Direct Fast-Path Exports (marked ⚡ below):** `overlay/tools/wasm-runtime/runtime.c` (and `vendor/tinyscript-0.1.0-src/tools/wasm-runtime/runtime.c`) — hot intrinsics (`value_add`, `cell_read`, `shape_read`, `array_read`, etc.) implemented directly in C to bypass the interpreter's operand stack and dispatch loop, falling back to `ta_general_<name>` only on slow paths.
4. **Core C Implementations:** Dispatched by `ta_call_intrinsic()` in `vendor/tinyscript-0.1.0-src/src/interpreter.c` and implemented across `vendor/tinyscript-0.1.0-src/src/` (`value.c`, `object.c`, `property.c`, `string.c`, `collection.c`, `bigint.c`, `promise.c`, `linked.c`, `regexp.c`, `realm.c`, `builtin-*.c`).

*(Non-function imports: `tinyscript.memory` is the shared linear memory and `tinyscript.exception` is the `i64` WASM exception tag defined in `vendor/tinyscript-0.1.0-src/tools/wasm-runtime/throw.s`.)*

---

### 6.1 Closures, Cells & Function Calls (22)
- `cell_new` ⚡ — Allocate a heap cell for a captured lexical variable (initialized to TDZ or a value).
- `cell_init` ⚡ — First write to a lexical cell (clears Temporal Dead Zone).
- `cell_read` ⚡ — Read a captured variable from its heap cell (throws `ReferenceError` if still TDZ).
- `cell_write` ⚡ — Mutate an existing heap cell.
- `closure_new` — Allocate a JS closure object bound to a `funcref` table slot and capture count.
- `closure_capture` — Attach a captured cell handle to a newly created closure.
- `closure_cell` ⚡ — Fetch the *i*-th captured cell handle from the active callee closure.
- `dispatch_slot` ⚡ — Resolve a JS callable value to its `funcref` table slot (or native fallback).
- `function_slot` — Extract the table slot index of a guest function.
- `function_name` — Set the `.name` property of a dynamically named function.
- `call_native` — Call a built-in native function (general 3-value form).
- `call_native_pair` — Call a built-in native function with 2 arguments.
- `call_unary` ⚡ — Fast-path unary call to a callable/native.
- `call_native_frame/N` — Call a native/guest function with an *N*-lane counted frame.
- `call_overflow` — Read overflow arguments beyond the fixed frame width (`> TA_SPREAD_WIDTH`).
- `argument_length` — Get the length of an argument/spread list.
- `bounded_argument_length` — Get argument list length clamped to a bound.
- `arguments_from_array` — Create a JS `arguments` object from an array of passed arguments.
- `builtin_function` — Look up a realm built-in function value by ID.
- `builtin_override` — Check if a built-in method/prototype has been user-overridden.
- `linked_function` — Create a closure referencing a dynamically compiled (`eval`/`new Function`/linked) module.
- `linked_call_frame/N` — Dispatch an *N*-lane call into a linked/lazy-loaded AOT module.

### 6.2 Dynamic Value Operations, Coercion & Numbers (24)
- `value_number` ⚡ — Box an `f64` into a canonical NaN-boxed `i64`.
- `value_truth` ⚡ — JS `ToBoolean(v)` → `i32` (`0` or `1`).
- `value_equal` ⚡ — JS strict equality (`===`).
- `value_loose_equal` — JS abstract equality (`==`).
- `value_typeof` ⚡ — JS `typeof v` → string handle.
- `value_default` ⚡ — Default value check (`v === undefined ? fallback : v`).
- `value_add` ⚡ — JS `+` (number addition, string concatenation, BigInt addition).
- `value_arithmetic` — Generic binary arithmetic (`-`, `*`, `/`, `%`, `**`, bitwise) by opcode.
- `value_update` — JS `++` / `--` numeric/BigInt update.
- `value_negate` — JS unary `-v`.
- `value_bit_not` — JS unary `~v`.
- `value_numeric_plus` — JS unary `+v` (`ToNumber`, throws on Symbol/BigInt).
- `value_relational` ⚡ — JS `<`, `<=`, `>`, `>=` comparison.
- `value_to_number` — JS `ToNumber(v)` → `f64`.
- `value_to_bigint` — JS `ToBigInt(v)` → BigInt handle.
- `value_to_string` — JS `ToString(v)` → string handle.
- `value_number_predicate` — `Number.isFinite` / `isNaN` / `isInteger` / `isSafeInteger` checks.
- `value_read_field` ⚡ — Fast-path named property read on any JS value (handling primitives/boxing).
- `number_remainder` ⚡ — IEEE-754 floating-point `%` (`fmod`).
- `number_power` — IEEE-754 `**` (`pow`).
- `number_int32` — JS `ToInt32(f64)` → `i32`.
- `number_case_index` — Dense `switch` lookup helper for numeric cases.
- `number_prototype` — Return `Number.prototype`.
- `math_original` — Check whether `Math.<fn>` is still the unmodified original intrinsic.

### 6.3 Objects, Properties & Static Shapes (36)
- `object_literal` — Allocate a new empty ordinary JS object (`{}`).
- `object_literal_proto` — Set `__proto__` on an object literal being constructed.
- `object_define` — Define an own data property on an object literal.
- `object_define_named` — Define an own property with a dynamic/computed key (setting inferred function name).
- `object_from_field` — Allocate an object initialized with a single field.
- `object_root` — Return `Object.prototype`.
- `object_prototype` — `Object.getPrototypeOf(v)`.
- `object_set_prototype` — `Object.setPrototypeOf(o, proto)`.
- `object_create` — `Object.create(proto, props)`.
- `object_box` — `ToObject` / `new Number` / `new String` / `new Boolean` / `Object(bigint)`.
- `object_has_own` — `Object.hasOwn(o, key)`.
- `object_read_field` — Read a known field from an ordinary object handle.
- `object_spread` — Copy own enumerable properties into an object literal (`{ ...src }`).
- `object_keys` / `object_values` / `object_entries` — `Object.keys` / `values` / `entries`.
- `object_names` / `object_symbols` — `Object.getOwnPropertyNames` / `getOwnPropertySymbols`.
- `reflect_keys` — `Reflect.ownKeys(o)`.
- `shape_literal/N` — Allocate an *N*-field object literal directly from a pre-compiled `tinyscript.layouts` shape.
- `shape_read` ⚡ — Inline-cached O(1) property read using a compile-time predicted slot ordinal.
- `shape_write` — Inline-cached property write using a predicted slot ordinal.
- `property_read` — Generic `obj[key]` read (prototype chain, getters, proxies).
- `property_write` ⚡ — Generic `obj[key] = val` write (setters, proxies, strict mode).
- `property_has` — JS `key in obj`.
- `property_delete` — JS `delete obj[key]`.
- `property_name` — JS `ToPropertyKey(v)` (string or symbol).
- `apply_descriptor` — `Object.defineProperty` / `Reflect.defineProperty` descriptor application.
- `apply_staged_properties` — Commit staged properties during object literal / `Object.defineProperties` setup.
- `assign_source` — `Object.assign` source copy helper.
- `own_enumerable` — Test whether an own property is enumerable.
- `collect_own_value` — Collect own enumerable keys/values/entries during traversal.
- `require_object` — Throw `TypeError` if value is not an object (null/undefined/primitive guard).
- `ordinary_instance` ⚡ — Check `obj instanceof Ctor` fast path.
- `instance_method` ⚡ — Look up a method on an object/primitive prototype.
- `static_original` — Check if a static built-in method (e.g. `Object.keys`) is unmodified.

### 6.4 Classes, Constructors & Inheritance (15)
- `construct_receiver` — Allocate `this` instance for `new Ctor(...)`.
- `construct_result` — Finalize constructor return value (object return overrides `this`).
- `construct_with_target` — Construct with explicit `new.target` (`Reflect.construct` / `super()`).
- `construct_native_frame/N` — Invoke a native/guest constructor with an *N*-lane frame.
- `construct_bound_frame/N` — Invoke a bound/super constructor with an *N*-lane frame.
- `require_constructor` — Throw `TypeError` if callee is not constructible.
- `constructor_original` — Check if a built-in constructor (`Array`, `Map`, etc.) is unmodified.
- `class_extends` — Wire `class Sub extends Base` prototype & constructor chains.
- `class_method` — Install an instance, static, getter, or setter method on a class/prototype.
- `super_constructor` — Look up the superclass constructor for `super(...)`.
- `bind_super` — Initialize `this` in a derived constructor after `super(...)` (throws if already initialized).
- `derived_result` — Validate derived constructor return value (`this` vs returned object).
- `field_register` — Register a class instance/static field initializer or private brand.
- `field_define` — Define a class field on an instance (`DefineField`).
- `private_name` — Allocate a unique private field/method/accessor/brand symbol for a class.

### 6.5 Arrays (18)
- `array_new` — Allocate an empty JS `Array`.
- `array_single` — Allocate a 1-element `Array`.
- `array_append` — Push an element onto an `Array` during literal/spread construction.
- `array_hole` — Append an elided hole (`[1, , 3]`) to an `Array`.
- `array_length` — Read `arr.length` as `f64`.
- `array_set_length` — Set `arr.length = n`.
- `array_read` ⚡ — Read `arr[index]` → NaN-boxed `i64`.
- `array_write` ⚡ — Write `arr[index] = val`.
- `array_has` — Check if index exists in `arr` (distinguishes holes from `undefined`).
- `array_define_element` — Define an array element with `CreateDataProperty`.
- `array_pop` — `arr.pop()`.
- `array_unpack` — Unpack an array/iterable for destructuring or spread.
- `array_is_array` — `Array.isArray(v)`.
- `array_lookup_method` — Fast-path `Array.prototype` method lookup.
- `array_number_span` — Extract a contiguous dense numeric span for fast array operations.
- `array_concat_item` — Append an item/spreadable array during `Array.prototype.concat`.
- `array_concat_finish` — Finalize `Array.prototype.concat` result.
- `array_prototype` — Return `Array.prototype`.

### 6.6 Strings & Template Literals (37)
- `string_equal` ⚡ — Exact UTF-16 equality between two string handles.
- `string_length` — UTF-16 code unit length (`str.length`).
- `string_concat` — Concatenate two string handles.
- `string_join_2` .. `string_join_8` — Fused *k*-way string/template-literal concatenation (7 intrinsics).
- `string_part_default` / `string_part_text` — Coerce template literal / `+` parts to string.
- `string_coerce` — Coerce value to string (throws on Symbol).
- `string_to_number` — Parse string to `f64` (`ToNumber`).
- `string_char_at` / `string_char_code_at` / `string_code_unit` — Indexed character & code-unit access.
- `string_at` / `string_code_point_at` — `String.prototype.at` / `codePointAt`.
- `string_iter_element` — Next Unicode code point for `for..of` over strings.
- `string_slice` / `string_substring` — Substring extraction.
- `string_index_of` / `string_last_index_of` — Substring search.
- `string_includes` / `string_starts_with` / `string_ends_with` — Substring predicates.
- `string_trim` / `string_trim_start` / `string_trim_end` — Whitespace trimming.
- `string_repeat` / `string_pad_start` / `string_pad_end` — Repetition & padding.
- `string_is_well_formed` / `string_to_well_formed` — Lone-surrogate checks & replacement.
- `string_prototype` — Return `String.prototype`.

### 6.7 BigInt (16)
- `bigint_literal` — Parse a compiled BigInt literal into a heap BigInt handle.
- `bigint_from_number` / `bigint_from_string` / `bigint_to_number` — Conversions to/from `number` and `string`.
- `bigint_add` / `bigint_subtract` / `bigint_multiply` / `bigint_divide` / `bigint_remainder` / `bigint_power` / `bigint_negate` — Arbitrary-precision arithmetic.
- `bigint_compare` / `bigint_nonzero` — Ordering comparison and truthiness check.
- `bigint_as_int_n` / `bigint_as_uint_n` — `BigInt.asIntN` / `BigInt.asUintN`.
- `bigint_prototype` — Return `BigInt.prototype`.

### 6.8 Collections: `Set`, `Map`, `WeakMap`, `WeakSet`, `WeakRef` (36)
- **Set (13):** `set_new`, `set_size`, `set_add`, `set_has`, `set_delete`, `set_clear`, `set_add_value`, `set_has_value`, `set_delete_value`, `set_from_set`, `set_from_string`, `set_from_array`, `set_consume`.
- **Map (10):** `map_new`, `map_size`, `map_set`, `map_get`, `map_has`, `map_delete`, `map_clear`, `map_from_map`, `map_from_array`, `map_consume`.
- **WeakMap (6):** `weak_map_new`, `weak_map_set`, `weak_map_get`, `weak_map_has`, `weak_map_delete`, `weak_map_consume`.
- **WeakSet (5):** `weak_set_new`, `weak_set_add`, `weak_set_has`, `weak_set_delete`, `weak_set_consume`.
- **WeakRef (2):** `weak_ref_new`, `weak_ref_deref`.

### 6.9 Iterators, Generators, `async` / `await` & Promises (19)
- `iter_make` / `iter_step` / `iter_next` / `iter_result_done` / `iter_result_value` / `iterator_fallback` — Built-in & protocol iteration (`for..of`, spread, destructuring).
- `generator_start` / `generator_yield` / `generator_return` / `generator_delegate` / `generator_complete` — Generator lifecycle, `yield`, `yield*`, and completion.
- `yield_number` / `yield_value` / `yield_guarded` / `yield_guarded_value` / `resume_kind` — Low-level frame parking/resumption and resume-mode inspection (`next` / `return` / `throw`).
- `async_start` — Start an `async` function and allocate its returned `Promise`.
- `promise_operation` — Internal Promise operations (resolve, reject, settle, drain job queue).
- `run_interpreted/N` — Execute a suspending function's Backend A register bytecode (`tinyscript.bc`) on the parkable interpreter stack.

### 6.10 Symbols, RegExp, Errors & JSON (18)
- **Symbols (4):** `symbol_new` (`Symbol()`), `symbol_for` (`Symbol.for`), `symbol_key_for` (`Symbol.keyFor`), `symbol_description`.
- **RegExp (4):** `regexp_new` ⚡, `regexp_descriptor` ⚡, `regexp_uncompiled` (dynamic `new RegExp`), `regexp_prototype`.
- **Errors (3):** `error_new` (construct `Error`/`TypeError`/`RangeError`/etc.), `error_prototype`, `error_is_error` (`Error.isError`).
- **JSON (7):** `json_parse`, `json_stringify`, `json_parse_library`, `json_stringify_library`, `json_parse_two`, `json_stringify_two`, `json_stringify_three`.

### 6.11 Modules, Globals, Sessions, `eval` & Host I/O (22)
- `global_object` / `global_declare` / `global_put` / `planned_global` — `globalThis` lookup and script global declarations.
- `script_environment` / `initialize_lexical` — Top-level script lexical environment checks (`let`/`const`/`var`).
- `module_initialized` ⚡ — Check a module binding's TDZ flag (throws `ReferenceError` if uninitialized).
- `namespace_new` — Create an ES module namespace exotic object (`import * as ns`).
- `read_intrinsic_binding` ⚡ — Read a realm-level intrinsic binding slot.
- `session_read` / `session_write` — Read/write session variables (and direct-`eval` module bindings).
- `compile_source` — Runtime compilation for `eval()` / `new Function()` (linked images).
- `clock_now` / `random_next` — `Date.now()` / `performance.now()` and `Math.random()`.
- `log_number` / `log_text` / `log_arguments` / `log_value` / `bigint_log` / `string_log` — `console.log` host output paths.
- `host_request` / `host_request_async` / `host_notify` — `tinyscript:host` CBOR RPC calls (used in this repo for sync/async lazy module loading).

*(Note: `type_error`, `proxy_target`, `proxy_handler`, `ordinary_operation`, and the ~90 `arr_*`/`coll_*`/`prom_*`/`web_*`/`sr_*` entries in `ta_intrinsics[]` are privileged built-in intrinsics used internally by TinyScript's precompiled JS built-ins, not directly imported by guest WASM modules.)*

---

## 7. Key Source Files Reference

| Component | File |
|---|---|
| Compiler entry point & pipeline orchestration | `vendor/tinyscript-0.1.0-src/src/compiler.c` |
| Resumable module discovery & CommonJS wrap | `vendor/tinyscript-0.1.0-src/src/discovery.c`, `commonjs.c` |
| CST parser | `vendor/tinyscript-0.1.0-src/tinyparse/src/` |
| Scope, binding, capture & shape resolution | `vendor/tinyscript-0.1.0-src/src/resolve.c`, `resolve.h` |
| TypeScript type hints & shape propagation | `vendor/tinyscript-0.1.0-src/src/hints.c`, `hints.h` |
| CST → Typed IR lowering & inlining | `vendor/tinyscript-0.1.0-src/src/lower-tree*.c` |
| IR representation & Backend B (WASM) emitter | `vendor/tinyscript-0.1.0-src/src/ir.h`, `ir.c` |
| IR optimizer & dominator-scoped Box CSE | `vendor/tinyscript-0.1.0-src/src/ir-opt.c` |
| Backend A (register bytecode) emitter | `vendor/tinyscript-0.1.0-src/src/emit-bc.c` |
| Shadow-stack & shared-globals WASM rewrite | `vendor/tinyscript-0.1.0-src/src/shadow.c`, `shadow.h` |
| WASM binary assembly & custom sections | `vendor/tinyscript-0.1.0-src/src/emit.c` |
| Standalone WASM + runtime merger | `vendor/tinyscript-0.1.0-src/src/wasm-merge.c` |
| WASM exception throw assembly helper | `vendor/tinyscript-0.1.0-src/tools/wasm-runtime/throw.s` |
| Shared-heap AOT CLI & multi-module runtime | `tools/compile-linked.c`, `patches/core-linked-aot.patch`, `overlay/tools/wasm-runtime/runtime.c` |
