#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$ROOT/build}"
VENDOR="${VENDOR:-$ROOT/vendor}"
TS_VER="0.1.0"
ZIG_VER="0.14.0"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

mkdir -p "$BUILD" "$VENDOR"

# 1. Resolve zig (use ZIG env, PATH, or download Zig 0.14.0 into vendor/)
if [ -n "${ZIG:-}" ] && [ -x "$ZIG" ]; then
  :
elif command -v zig >/dev/null 2>&1; then
  ZIG="$(command -v zig)"
else
  ZIG="$VENDOR/zig/zig"
  if [ ! -x "$ZIG" ]; then
    ARCH="$(uname -m)"
    OS="$(uname -s | tr '[:upper:]' '[:lower:]')"
    ZIG_TAR="zig-${OS}-${ARCH}-${ZIG_VER}.tar.xz"
    echo "Downloading Zig ${ZIG_VER} (${ZIG_TAR})..."
    curl -fsSL "https://ziglang.org/download/${ZIG_VER}/${ZIG_TAR}" -o "$VENDOR/$ZIG_TAR"
    mkdir -p "$VENDOR/zig"
    tar -xJf "$VENDOR/$ZIG_TAR" -C "$VENDOR/zig" --strip-components=1
    rm -f "$VENDOR/$ZIG_TAR"
  fi
fi

# 2. Fetch and patch tinyscript-0.1.0-src
SRC="$VENDOR/tinyscript-${TS_VER}-src"
if [ ! -d "$SRC" ]; then
  TAR="$VENDOR/tinyscript-${TS_VER}-src.tar.gz"
  if [ ! -f "$TAR" ]; then
    echo "Downloading tinyscript-${TS_VER}-src.tar.gz..."
    curl -fsSL "https://github.com/tinyactors-dev/tinyscript/releases/download/v${TS_VER}/tinyscript-${TS_VER}-src.tar.gz" -o "$TAR"
  fi
  tar -xzf "$TAR" -C "$VENDOR"
  echo "Applying patches/core-linked-aot.patch..."
  if command -v git >/dev/null 2>&1; then
    (cd "$SRC" && git apply --unsafe-paths "$ROOT/patches/core-linked-aot.patch")
  else
    (cd "$SRC" && patch -p1 < "$ROOT/patches/core-linked-aot.patch")
  fi
fi
cp "$ROOT"/overlay/tools/wasm-runtime/* "$SRC/tools/wasm-runtime/"

# 3. Build tinyscript-runtime-core.wasm
WASM_OUT="$BUILD/wasm32"
mkdir -p "$WASM_OUT/obj"

if [ ! -f "$BUILD/tinyscript-runtime-core.wasm" ]; then
  echo "Generating wasm-runtime-exports.inc..."
  cc -std=c11 -O2 -I"$SRC/include" -I"$SRC/src" -I"$SRC/generated" -I"$SRC/tinyparse/include" \
    "$SRC/tools/wasm-runtime/generate.c" -o "$WASM_OUT/generate"
  "$WASM_OUT/generate" > "$WASM_OUT/wasm-runtime-exports.inc"

  echo "Assembling throw.s..."
  "$ZIG" clang -target wasm32-freestanding -mexception-handling -c "$SRC/tools/wasm-runtime/throw.s" -o "$WASM_OUT/throw.o"

  WASM_FLAGS="-O2 -std=c11 -ffreestanding -fno-builtin -mbulk-memory -fvisibility=hidden -I$SRC/include -I$SRC/src -I$SRC/generated -I$SRC/tinyparse/include -I$WASM_OUT"
  compile_wasm() {
    local src="$1" obj="$2"
    [ -f "$obj" ] && return 0
    "$ZIG" cc -target wasm32-freestanding $WASM_FLAGS -c "$src" -o "$obj"
  }
  export -f compile_wasm
  export ZIG WASM_FLAGS

  SKIP=" compiler binding code commonjs discovery emit emit-bc estree hints imports ir ir-opt literal place protocol resolve shadow source "
  list=""
  for f in "$SRC"/src/*.c; do
    base="$(basename "$f" .c)"
    case "$base" in lower-tree*) continue ;; esac
    case "$SKIP" in *" $base "*) continue ;; esac
    list+="$f $WASM_OUT/obj/src_${base}.o"$'\n'
  done
  list+="$SRC/tools/wasm-runtime/no-compiler.c $WASM_OUT/obj/no_compiler.o"$'\n'
  list+="$SRC/tools/wasm-runtime/runtime.c $WASM_OUT/obj/runtime.o"$'\n'

  echo "Compiling $(printf "%s" "$list" | wc -l) wasm32 units (jobs=$JOBS)..."
  printf "%s" "$list" | xargs -P"$JOBS" -n2 bash -c 'compile_wasm "$1" "$2"' _

  echo "Linking build/tinyscript-runtime-core.wasm..."
  "$ZIG" wasm-ld --no-entry --export-table --export=exception --gc-sections --strip-debug -z stack-size=1048576 \
    "$WASM_OUT"/obj/*.o "$WASM_OUT/throw.o" -o "$BUILD/tinyscript-runtime-core.wasm"
fi

# 4. Build host compile-linked tool (downloads prebuilt libtinyscript-runtime.a if PREBUILT_RUNTIME_LIB not set)
HOST_OUT="$BUILD/host"
mkdir -p "$HOST_OUT/obj"

if [ ! -x "$BUILD/compile-linked" ]; then
  if [ -z "${PREBUILT_RUNTIME_LIB:-}" ]; then
    ARCH="$(uname -m)"
    OS="$(uname -s | tr '[:upper:]' '[:lower:]')"
    [ "$OS" = "darwin" ] && OS="macos"
    PREBUILT_DIR="$VENDOR/tinyscript-bin"
    PREBUILT_RUNTIME_LIB="$PREBUILT_DIR/lib/libtinyscript-runtime.a"
    if [ ! -f "$PREBUILT_RUNTIME_LIB" ]; then
      echo "Fetching prebuilt libtinyscript-runtime.a (${ARCH}-${OS})..."
      mkdir -p "$PREBUILT_DIR"
      curl -fsSL "https://github.com/tinyactors-dev/tinyscript/releases/download/v${TS_VER}/tinyscript-no-wasm-${TS_VER}-${ARCH}-${OS}.tar.gz" \
        | tar -xz -C "$PREBUILT_DIR" --strip-components=1
    fi
  fi

  compile_host() {
    local src="$1" obj="$2" extra="$3"
    [ -f "$obj" ] && return 0
    cc -std=c11 -O0 -ffreestanding -fno-builtin $extra -I"$SRC/include" -I"$SRC/src" -I"$SRC/generated" -I"$SRC/tinyparse/include" -c "$src" -o "$obj"
  }
  export -f compile_host
  export SRC

  list=""
  for name in binding code commonjs compiler discovery emit emit-bc estree hints imports ir ir-opt literal place protocol resolve shadow source; do
    list+="$SRC/src/${name}.c $HOST_OUT/obj/src_${name}.o -DNONE"$'\n'
  done
  for f in "$SRC"/src/lower-tree*.c; do
    b="$(basename "$f" .c)"
    list+="$f $HOST_OUT/obj/src_${b}.o -DNONE"$'\n'
  done
  for f in "$SRC"/tinyparse/src/*.c; do
    b="$(basename "$f" .c)"
    [ "$b" = "cli" ] && continue
    list+="$f $HOST_OUT/obj/tp_${b}.o -I$SRC/tinyparse/src"$'\n'
  done
  for f in "$SRC"/generated/*-parser.c; do
    b="$(basename "$f" .c)"
    list+="$f $HOST_OUT/obj/gen_${b}.o -I$SRC/tinyparse/src"$'\n'
  done

  echo "Compiling $(printf "%s" "$list" | wc -l) host compiler units (jobs=$JOBS)..."
  printf "%s" "$list" | xargs -P"$JOBS" -n3 bash -c 'compile_host "$1" "$2" "$3"' _
  ar rcs "$HOST_OUT/libcompiler.a" "$HOST_OUT"/obj/*.o
  cc -std=c11 -O0 -I"$SRC/include" -I"$SRC/src" -I"$SRC/generated" -I"$SRC/tinyparse/include" \
    "$ROOT/tools/compile-linked.c" -Wl,--start-group "$HOST_OUT/libcompiler.a" "$PREBUILT_RUNTIME_LIB" -Wl,--end-group -o "$BUILD/compile-linked"
fi

# 5. Compile the demo & test --no-link AOT modules (release/stripped by default; pass DEBUG=1 for unstripped)
mkdir -p "$BUILD/mods"
EXTRA_FLAGS=()
[ "${DEBUG:-0}" != "1" ] && EXTRA_FLAGS+=(--release)
"$BUILD/compile-linked" --primary "${EXTRA_FLAGS[@]}" "$ROOT/mods/app.ts" -o "$BUILD/mods/app.wasm"
"$BUILD/compile-linked" --primary "${EXTRA_FLAGS[@]}" "$ROOT/mods/guest_app.ts" -o "$BUILD/mods/guest_app.wasm"
for mod in math_plugin formatter_plugin hardening_plugin dynamic_plugin async_plugin; do
  "$BUILD/compile-linked" --linked "${EXTRA_FLAGS[@]}" "$ROOT/mods/${mod}.ts" -o "$BUILD/mods/${mod}.wasm"
done
"$BUILD/compile-linked" --linked "${EXTRA_FLAGS[@]}" --module-name lib01 "$ROOT/mods/lib01.ts" -o "$BUILD/mods/lib01.wasm"
"$BUILD/compile-linked" --linked "${EXTRA_FLAGS[@]}" --external lib01 "$ROOT/mods/app01.ts" -o "$BUILD/mods/app01.wasm"
"$BUILD/compile-linked" --linked "${EXTRA_FLAGS[@]}" --external lib01 "$ROOT/mods/app02.ts" -o "$BUILD/mods/app02.wasm"
"$BUILD/compile-linked" --linked "${EXTRA_FLAGS[@]}" --module-name lib02 "$ROOT/mods/lib02.ts" -o "$BUILD/mods/lib02.wasm"
"$BUILD/compile-linked" --linked "${EXTRA_FLAGS[@]}" --external lib02 "$ROOT/mods/app03.ts" -o "$BUILD/mods/app03.wasm"
"$BUILD/compile-linked" --linked "${EXTRA_FLAGS[@]}" --external lib02 "$ROOT/mods/app04.ts" -o "$BUILD/mods/app04.wasm"
{ cat "$ROOT/mods/lib02.ts"; echo ""; sed '/from "\.\/lib02"/d' "$ROOT/mods/bench_signals.ts"; } > "$BUILD/bench_signals_bundled.ts"
"$BUILD/compile-linked" --linked "${EXTRA_FLAGS[@]}" "$BUILD/bench_signals_bundled.ts" -o "$BUILD/mods/bench_signals.wasm"

echo "Build complete:"
ls -lh "$BUILD/tinyscript-runtime-core.wasm" "$BUILD/compile-linked" "$BUILD/mods/"*.wasm
