#!/usr/bin/env bash
# Compile and run the C ABI smoke test (static + shared), the sequential golden
# PCM vectors and the CLI smoke checks against the built data asset.
# Requires ./scripts/build_ffi.sh to have staged dist/ and the data asset built
# under build/data-assets/espeak (run scripts/gate.sh, or set
# ESPEAK_TTS_TEST_DATA_PARENT to a parent directory containing espeak-data).
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

CC="${CC:-cc}"
CXX="${CXX:-g++}"
STATIC_CXX_FLAGS=(-Wl,--push-state,-Bstatic -lstdc++ -lgcc -lgcc_eh -Wl,--pop-state -lm -lpthread -ldl)
ICONS_DIR="$ROOT/tests/fixtures/icons"
DATA_PARENT="${ESPEAK_TTS_TEST_DATA_PARENT:-}"
if [ -z "$DATA_PARENT" ]; then
    DATA_PARENT="$ROOT/build/test-data"
    if [ ! -d "$DATA_PARENT/espeak-data" ]; then
        rm -rf "$DATA_PARENT"
        mkdir -p "$DATA_PARENT"
        ARCHIVE="$ROOT/build/data-assets/espeak/espeak-data-1.0.1.tar.gz"
        if [ ! -f "$ARCHIVE" ]; then
            echo "ffi_c_test.sh: missing $ARCHIVE (run tools/voicepacks.py build)" >&2
            exit 1
        fi
        python3 -I - "$ARCHIVE" "$DATA_PARENT" <<'PY'
import sys, tarfile
from pathlib import Path
archive, dest = Path(sys.argv[1]), Path(sys.argv[2])
with tarfile.open(archive, "r:*") as tf:
    members = tf.getmembers()
    for m in members:
        if m.name.startswith("/") or ".." in Path(m.name).parts:
            raise SystemExit("unsafe archive member: " + m.name)
    try:
        tf.extractall(dest / "espeak-data", members, filter="data")
    except TypeError:  # Python < 3.12 (Debian 11 has 3.9)
        tf.extractall(dest / "espeak-data", members)
PY
    fi
fi
if [ ! -f dist/lib/libespeak_tts.a ] || [ ! -f dist/lib/libespeak_tts.so ] || \
   [ ! -f dist/include/espeak_tts.h ] || [ ! -f dist/bin/espeak-tts ]; then
    echo "ffi_c_test.sh: dist artifacts missing; run scripts/build_ffi.sh" >&2
    exit 1
fi
mkdir -p build

echo "== static C ABI smoke =="
"$CC" -O2 -Wall -Wextra -I dist/include tests/c/abi_smoke.c \
    dist/lib/libespeak_tts.a "${STATIC_CXX_FLAGS[@]}" -o build/abi_smoke_static
./build/abi_smoke_static "$DATA_PARENT" "$ICONS_DIR"

echo "== shared C ABI smoke =="
"$CC" -O2 -Wall -Wextra -I dist/include tests/c/abi_smoke.c \
    -Ldist/lib -lespeak_tts -Wl,-rpath,"$ROOT/dist/lib" -lm -lpthread \
    -o build/abi_smoke_shared
LD_LIBRARY_PATH="$ROOT/dist/lib" ./build/abi_smoke_shared "$DATA_PARENT" "$ICONS_DIR"

echo "== exported symbols (shared library) =="
SYMS="$(nm -D --defined-only dist/lib/libespeak_tts.so | awk '{print $3}' | sort)"
if printf '%s\n' "$SYMS" | grep -v '^espeak_tts_' | grep -q .; then
    echo "unexpected exported symbol in libespeak_tts.so" >&2
    printf '%s\n' "$SYMS" | grep -v '^espeak_tts_' >&2
    exit 1
fi
printf '%s\n' "$SYMS" | wc -l

echo "== shared library runtime dependencies =="
LDD_SHARED="$(ldd dist/lib/libespeak_tts.so)"
printf '%s\n' "$LDD_SHARED"
if printf '%s\n' "$LDD_SHARED" | grep -Ev 'linux-vdso|libm\.so|libpthread\.so|libc\.so|ld-linux' | grep -q '=>'; then
    echo "unexpected runtime dependency in libespeak_tts.so" >&2
    exit 1
fi
if printf '%s\n' "$LDD_SHARED" | grep -Eq 'libespeak|libstdc\+\+|libgcc_s'; then
    echo "libespeak_tts.so must not depend on libespeak/libstdc++/libgcc_s" >&2
    exit 1
fi

echo "== sequential golden PCM vectors =="
"$CXX" -std=c++17 -O2 -Wall -Wextra -I dist/include tests/c/vector_runner.cpp \
    dist/lib/libespeak_tts.a "${STATIC_CXX_FLAGS[@]}" -o build/vector_runner
python3 -I tools/run_golden.py --runner "$ROOT/build/vector_runner" \
    --data-parent "$DATA_PARENT" --bin "$ROOT/dist/bin/espeak-tts"

echo "== CLI smoke =="
test "$(dist/bin/espeak-tts --abi-version)" = "1"
test "$(dist/bin/espeak-tts --version)" = "espeak-tts 0.1.0"
dist/bin/espeak-tts --data-parent "$DATA_PARENT" --list-voices > build/cli-voices.json
python3 -I - "$ROOT/build/cli-voices.json" <<'PY'
import json, sys
v = json.load(open(sys.argv[1], encoding="utf-8"))
assert len(v) > 50, len(v)
names = {(x["name"], x["language"]) for x in v}
assert ("default", "en") in names, "missing default/en"
assert ("russian", "ru") in names, "missing russian/ru"
assert all(not any(ch.isspace() for ch in x["name"]) for x in v)
PY
dist/bin/espeak-tts --data-parent "$DATA_PARENT" --wav build/cli-smoke.wav -- "Hello world"
python3 -I - "$ROOT/build/cli-smoke.wav" <<'PY'
import sys, wave
with wave.open(sys.argv[1], "rb") as w:
    assert w.getnchannels() == 1
    assert w.getsampwidth() == 2
    assert w.getframerate() == 22050
    assert w.getnframes() > 1000
PY
dist/bin/espeak-tts --data-parent "$DATA_PARENT" --marks build/cli-marks.txt --quiet \
    --ssml -- "hello <mark name=\"a\"/> world <mark name=\"b\"/>" >/dev/null
grep -q '^MARK a ' build/cli-marks.txt
grep -q '^MARK b ' build/cli-marks.txt

echo "ffi_c_test OK"
