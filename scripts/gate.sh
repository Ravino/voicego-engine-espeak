#!/usr/bin/env bash
# Full local gate: build native classic eSpeak + wrapper, package the data
# asset deterministically, run C ABI/CLI/golden tests, audit symbols/linkage,
# deterministic double packaging and Python tooling tests.
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

export TMPDIR="${TMPDIR:-$ROOT/tmp}"
mkdir -p "$TMPDIR" "$ROOT/build"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"

echo "== build classic eSpeak + wrapper (jobs=$JOBS) =="
./scripts/build_ffi.sh --rebuild-native

echo "== data asset deterministic double build =="
rm -rf build/data-assets/espeak build/data-assets/espeak-2
python3 -I tools/voicepacks.py build --input upstream/espeak \
    --out-dir build/data-assets/espeak --asset-version 1.0.1 \
    --source-url "https://snapshot.debian.org/package/espeak/1.48.15+dfsg-4/" \
    --source-revision "1.48.15+dfsg-4"
python3 -I tools/voicepacks.py build --input upstream/espeak \
    --out-dir build/data-assets/espeak-2 --asset-version 1.0.1 \
    --source-url "https://snapshot.debian.org/package/espeak/1.48.15+dfsg-4/" \
    --source-revision "1.48.15+dfsg-4"
cmp build/data-assets/espeak/espeak-data-1.0.1.tar.gz \
    build/data-assets/espeak-2/espeak-data-1.0.1.tar.gz
test "$(sha256sum build/data-assets/espeak/espeak-data-1.0.1.tar.gz | cut -d' ' -f1)" = \
     "08b56656b6ea1b39baca3ce74a32c2cc6e3a690a7349a6f62aa1524e2498c2bb"

echo "== voicepacks release package + verify + scan =="
rm -rf build/release-voicepacks
python3 -I tools/voicepacks.py package-release \
    --out-dir build/data-assets/espeak --release-dir build/release-voicepacks \
    --tag voicepacks-v1 --asset-version 1.0.1 >/dev/null
python3 -I tools/voicepacks.py verify --release-dir build/release-voicepacks \
    --asset-version 1.0.1 --rebuild-input upstream/espeak >/dev/null
python3 -I tools/voicepacks.py scan > build/voicepacks-scan.json
python3 -I -c 'import json,sys; d=json.load(open(sys.argv[1])); assert d["changed"] is False and d["status"]=="no-changes", d' build/voicepacks-scan.json

echo "== C ABI / CLI / golden =="
./scripts/ffi_c_test.sh

echo "== deterministic release bundle dry run =="
VERSION="$(tr -d '[:space:]' < VERSION)"
case "$(uname -m)" in
    x86_64|amd64) PLATFORM=linux-amd64 ;;
    aarch64|arm64) PLATFORM=linux-arm64 ;;
    *) echo "gate.sh: unsupported host architecture $(uname -m)" >&2; exit 1 ;;
esac
rm -rf build/dry-run-assets build/dry-run-assets-2
./scripts/package_release.sh "$VERSION" "$PLATFORM" "v$VERSION" build/dry-run-assets
./scripts/package_release.sh "$VERSION" "$PLATFORM" "v$VERSION" build/dry-run-assets-2
cmp "build/dry-run-assets/espeak-tts-${VERSION}-${PLATFORM}.tar.gz" \
    "build/dry-run-assets-2/espeak-tts-${VERSION}-${PLATFORM}.tar.gz"

echo "== Python tooling tests =="
python3 -I -m unittest discover -s tests/python -p 'test_*.py' -v

echo "gate OK"
