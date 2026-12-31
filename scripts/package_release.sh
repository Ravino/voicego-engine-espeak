#!/usr/bin/env bash
# Package a deterministic engine release bundle for one platform.
#
# Usage: scripts/package_release.sh PLATFORM [TAG] [OUTDIR]
# or:    scripts/package_release.sh VERSION PLATFORM [TAG] [OUTDIR]
#   PLATFORM linux-amd64 or linux-arm64
#   TAG      release tag (default: v$VERSION)
#   OUTDIR   output directory (default: release-assets)
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

FILE_VERSION="$(tr -d '[:space:]' < VERSION)"
if [ "${1:-}" = "linux-amd64" ] || [ "${1:-}" = "linux-arm64" ]; then
    VERSION="$FILE_VERSION"
    PLATFORM="$1"
    TAG="${2:-v$VERSION}"
    OUTDIR="${3:-release-assets}"
else
    VERSION="${1:-$FILE_VERSION}"
    PLATFORM="${2:?platform}"
    TAG="${3:-v$VERSION}"
    OUTDIR="${4:-release-assets}"
fi
if [ "$VERSION" != "$FILE_VERSION" ]; then
    echo "package_release.sh: VERSION $VERSION != VERSION file $FILE_VERSION" >&2
    exit 1
fi
case "$PLATFORM" in
    linux-amd64|linux-arm64) ;;
    *) echo "package_release.sh: unsupported platform $PLATFORM" >&2; exit 1 ;;
esac

for f in dist/lib/libespeak_tts.a dist/lib/libespeak_tts.so \
         dist/include/espeak_tts.h dist/bin/espeak-tts; do
    if [ ! -f "$f" ]; then
        echo "package_release.sh: missing $f (run scripts/build_ffi.sh first)" >&2
        exit 1
    fi
done

PLATFORM_ARCH="${PLATFORM#linux-}"
readelf -h dist/lib/libespeak_tts.a >/dev/null 2>&1 || true
# Verify all staticlib members match the requested ELF architecture.
python3 -I - "$ROOT/dist/lib/libespeak_tts.a" "$PLATFORM_ARCH" <<'PY'
import struct, sys
from pathlib import Path
data = Path(sys.argv[1]).read_bytes()
arch = sys.argv[2]
want_machine = 0x3E if arch == "amd64" else 0xB7
if not data.startswith(b"!<arch>\n"):
    raise SystemExit("libespeak_tts.a is not an ar archive")
pos = 8
seen = 0
while pos < len(data):
    if pos + 60 > len(data):
        raise SystemExit("truncated ar header")
    header = data[pos:pos+60]; pos += 60
    size = int(header[48:58].decode().strip())
    payload = data[pos:pos+size]
    pos += size + (size & 1)
    if not payload.startswith(b"\x7fELF"):
        continue
    if payload[4] != 2 or payload[5] != 1:
        raise SystemExit("non-ELF64 little-endian member in staticlib")
    machine = struct.unpack_from("<H", payload, 18)[0]
    if machine != want_machine:
        raise SystemExit(f"staticlib member machine {machine:#x} != {want_machine:#x} ({arch})")
    seen += 1
if seen == 0:
    raise SystemExit("staticlib has no object members")
PY

STAGE="$ROOT/build/release-stage-$PLATFORM"
rm -rf "$STAGE"
mkdir -p "$STAGE/include" "$STAGE/docs" "$STAGE/licenses" "$STAGE/configs" \
         "$STAGE/upstream"
install -m 0644 dist/lib/libespeak_tts.a "$STAGE/libespeak_tts.a"
install -m 0755 dist/lib/libespeak_tts.so "$STAGE/libespeak_tts.so"
install -m 0644 dist/include/espeak_tts.h "$STAGE/include/espeak_tts.h"
install -m 0755 dist/bin/espeak-tts "$STAGE/espeak-tts"
install -m 0644 README.md CHANGELOG.md LICENSE "$STAGE/"
install -m 0644 docs/*.md "$STAGE/docs/"
install -m 0644 licenses/*.txt "$STAGE/licenses/"
install -m 0644 configs/espeak.example.toml "$STAGE/configs/espeak.example.toml"
install -m 0644 upstream/PROVENANCE.md "$STAGE/upstream/PROVENANCE.md"
cp -R upstream/espeak "$STAGE/upstream/espeak"
printf '%s\n' "$VERSION" > "$STAGE/VERSION"
chmod 0644 "$STAGE/VERSION"

# Normalise timestamps and permissions inside the stage tree.
find "$STAGE" -type d -exec chmod 0755 {} +
find "$STAGE" -type f ! -perm -u+x -exec chmod 0644 {} +
find "$STAGE" -type f -perm -u+x -exec chmod 0755 {} +
find "$STAGE" -exec touch -h -d '@0' {} +

(
    cd "$STAGE"
    find . -type f ! -name SHA256SUMS -printf '%P\n' | LC_ALL=C sort \
        | while IFS= read -r rel; do printf '%s  %s\n' "$(sha256sum "$rel" | cut -d' ' -f1)" "$rel"; done \
        > SHA256SUMS
    chmod 0644 SHA256SUMS
    touch -d '@0' SHA256SUMS
)

mkdir -p "$OUTDIR"
ARCHIVE="espeak-tts-${VERSION}-${PLATFORM}.tar.gz"
(
    cd "$STAGE"
    find . -mindepth 1 -printf '%P\n' | LC_ALL=C sort \
        | tar --format=gnu --no-recursion --mtime='UTC 1970-01-01' \
              --owner=0 --group=0 --numeric-owner -cf - -T - \
        | gzip -n -9 > "$ROOT/$OUTDIR/$ARCHIVE"
)
(
    cd "$OUTDIR"
    sha256sum "$ARCHIVE" > "${ARCHIVE}.sha256"
)

CXX_VERSION="$(g++ --version 2>/dev/null | head -n 1 || echo unknown)"
python3 - "$ROOT/$OUTDIR" "$ARCHIVE" "$VERSION" "$TAG" "$PLATFORM" "$CXX_VERSION" "$STAGE" <<'PY'
import hashlib, json, os, sys
outdir, archive, version, tag, platform, cxx, stage = sys.argv[1:]
files = {}
for root, _dirs, names in os.walk(stage):
    for name in sorted(names):
        if name == "SHA256SUMS" and root == stage:
            continue
        path = os.path.join(root, name)
        rel = os.path.relpath(path, stage)
        h = hashlib.sha256()
        with open(path, "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
        files[rel] = h.hexdigest()
archive_hash = hashlib.sha256(open(os.path.join(outdir, archive), "rb").read()).hexdigest()
manifest = {
    "name": "espeak-tts",
    "version": version,
    "tag": tag,
    "platform": platform,
    "archive": archive,
    "archive_sha256": archive_hash,
    "cxx": cxx,
    "files": dict(sorted(files.items())),
}
path = os.path.join(outdir, f"espeak-tts-{version}-{platform}.manifest.json")
with open(path, "w", encoding="utf-8") as f:
    json.dump(manifest, f, indent=2, sort_keys=True)
    f.write("\n")
PY
echo "packaged:"
ls -l "$OUTDIR"
