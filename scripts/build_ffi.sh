#!/usr/bin/env bash
# Build the espeak_tts C ABI static/shared libraries and espeak-tts CLI.
# Expects the classic eSpeak native static archive staged under
# build/native/espeak (run scripts/build_espeak_native.sh or pass
# --rebuild-native). Stages dist/{lib,include,bin}.
set -Eeuo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

REBUILD_NATIVE=0
for arg in "$@"; do
    case "$arg" in
        --rebuild-native) REBUILD_NATIVE=1 ;;
        -h|--help)
            echo "usage: scripts/build_ffi.sh [--rebuild-native]"
            exit 0
            ;;
        *) echo "build_ffi.sh: unknown argument: $arg" >&2; exit 2 ;;
    esac
done

NATIVE_PREFIX="${ESPEAK_TTS_NATIVE_PREFIX:-$ROOT/build/native/espeak}"
CXX="${CXX:-g++}"
CC="${CC:-gcc}"
AR="${AR:-ar}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"

if [ "$REBUILD_NATIVE" -eq 1 ] || [ ! -f "$NATIVE_PREFIX/lib/libespeak.a" ] || \
   [ ! -f "$NATIVE_PREFIX/include/espeak/speak_lib.h" ]; then
    rm -rf "$NATIVE_PREFIX"
    mkdir -p "$(dirname "$NATIVE_PREFIX")"
    "$ROOT/scripts/build_espeak_native.sh" \
        --source "$ROOT/upstream/espeak" \
        --stage "$NATIVE_PREFIX" \
        --source-date-epoch "${SOURCE_DATE_EPOCH:-0}" \
        --jobs "$JOBS" \
        --force
fi

OBJ="$ROOT/build/obj"
rm -rf "$OBJ"
mkdir -p "$OBJ" "$ROOT/dist/lib" "$ROOT/dist/include" "$ROOT/dist/bin"

CXXFLAGS=(-std=c++17 -O2 -g0 -fPIC -fvisibility=hidden -fno-ident
          -ffile-prefix-map="$ROOT"=/espeak-tts
          -fdebug-prefix-map="$ROOT"=/espeak-tts
          -fmacro-prefix-map="$ROOT"=/espeak-tts
          -Wall -Wextra -Wno-unused-parameter
          -I "$ROOT/include" -I "$NATIVE_PREFIX/include")

for src in ringbuffer callback espeak_tts espeak_tts_cli; do
    "$CXX" "${CXXFLAGS[@]}" -c "$ROOT/src/${src}.cpp" -o "$OBJ/${src}.o"
done

# Combined static archive: wrapper objects first, then the pinned classic eSpeak
# objects (GPL-3.0-or-later). Deterministic GNU ar archive.
AR_MRI="$OBJ/ar.mri"
{
    echo "CREATE $OBJ/libespeak_tts.a"
    echo "ADDMOD $OBJ/ringbuffer.o"
    echo "ADDMOD $OBJ/callback.o"
    echo "ADDMOD $OBJ/espeak_tts.o"
    echo "ADDLIB $NATIVE_PREFIX/lib/libespeak.a"
    echo "SAVE"
    echo "END"
} > "$AR_MRI"
rm -f "$OBJ/libespeak_tts.a"
"$AR" -D -M < "$AR_MRI" 2>/dev/null || "$AR" -M < "$AR_MRI"

# Static C++ runtime link set (validated in Debian 11 / glibc 2.31). The final
# plugin binary then has no libstdc++/libgcc_s dynamic dependency.
STATIC_CXX_FLAGS=(-Wl,--push-state,-Bstatic -lstdc++ -lgcc -lgcc_eh -Wl,--pop-state -lm -lpthread -ldl)

# Optional shared library. Exports only espeak_tts_* symbols.
"$CC" -shared -o "$OBJ/libespeak_tts.so.tmp" \
    "$OBJ/ringbuffer.o" "$OBJ/callback.o" "$OBJ/espeak_tts.o" \
    -Wl,--start-group "$NATIVE_PREFIX/lib/libespeak.a" -Wl,--end-group \
    "${STATIC_CXX_FLAGS[@]}" \
    -Wl,--version-script="$ROOT/scripts/espeak_tts.map" \
    -Wl,--exclude-libs,ALL -Wl,-z,relro -Wl,-z,now -Wl,--build-id=none
mv -f "$OBJ/libespeak_tts.so.tmp" "$OBJ/libespeak_tts.so"

# CLI linked with the same static C++ runtime flags.
"$CC" -O2 -o "$OBJ/espeak-tts.tmp" "$OBJ/espeak_tts_cli.o" \
    "$OBJ/libespeak_tts.a" "${STATIC_CXX_FLAGS[@]}" \
    -Wl,-z,relro -Wl,-z,now -Wl,--build-id=none
mv -f "$OBJ/espeak-tts.tmp" "$OBJ/espeak-tts"

install -m 0644 "$OBJ/libespeak_tts.a" "$ROOT/dist/lib/libespeak_tts.a"
install -m 0755 "$OBJ/libespeak_tts.so" "$ROOT/dist/lib/libespeak_tts.so"
install -m 0644 "$ROOT/include/espeak_tts.h" "$ROOT/dist/include/espeak_tts.h"
install -m 0755 "$OBJ/espeak-tts" "$ROOT/dist/bin/espeak-tts"

echo "staged C ABI artifacts:"
ls -l "$ROOT/dist/lib/libespeak_tts.a" "$ROOT/dist/lib/libespeak_tts.so" \
      "$ROOT/dist/include/espeak_tts.h" "$ROOT/dist/bin/espeak-tts"
