#!/usr/bin/env bash
# Deterministically build, double-check, package and verify a voicepacks-vN
# snapshot from the committed vendored tree and lock/allowlist.
#
# Usage: scripts/voicepacks_candidate.sh TAG VERSION OUTDIR
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

TAG="${1:?tag}"
VERSION="${2:?asset version}"
OUTDIR="${3:-build/voicepacks-release}"

python3 -I - "$TAG" "$VERSION" <<'PY'
import json, sys
tag, version = sys.argv[1:]
lock = json.load(open("upstream-data.lock.json", encoding="utf-8"))
allow = json.load(open("configs/voicepacks-allowlist.json", encoding="utf-8"))
if lock.get("release_tag") != tag:
    raise SystemExit(f"lock release_tag {lock.get('release_tag')!r} != {tag!r}")
if str(lock.get("active_asset_version")) != version:
    raise SystemExit(f"lock active_asset_version {lock.get('active_asset_version')!r} != {version!r}")
assets = allow.get("assets") or []
if len(assets) != 1 or assets[0].get("asset_version") != version:
    raise SystemExit("allowlist asset_version does not match requested version")
PY

SRC_URL="$(python3 -I -c 'import json; print(json.load(open("upstream-data.lock.json", encoding="utf-8"))["source"]["source_url"])')"
SRC_REV="$(python3 -I -c 'import json; print(json.load(open("upstream-data.lock.json", encoding="utf-8"))["source"]["source_revision"])')"

rm -rf build/voicepacks-candidate-1 build/voicepacks-candidate-2 "$OUTDIR"
mkdir -p build
python3 -I tools/voicepacks.py build \
    --input upstream/espeak --out-dir build/voicepacks-candidate-1 \
    --asset-version "$VERSION" --source-url "$SRC_URL" --source-revision "$SRC_REV"
python3 -I tools/voicepacks.py build \
    --input upstream/espeak --out-dir build/voicepacks-candidate-2 \
    --asset-version "$VERSION" --source-url "$SRC_URL" --source-revision "$SRC_REV"

ARCHIVE="espeak-data-${VERSION}.tar.gz"
cmp "build/voicepacks-candidate-1/$ARCHIVE" "build/voicepacks-candidate-2/$ARCHIVE"

python3 -I tools/voicepacks.py package-release \
    --out-dir build/voicepacks-candidate-1 --release-dir "$OUTDIR" \
    --tag "$TAG" --asset-version "$VERSION" >/dev/null
python3 -I tools/voicepacks.py verify \
    --release-dir "$OUTDIR" --asset-version "$VERSION" \
    --rebuild-input upstream/espeak >/dev/null

python3 -I - "$OUTDIR" "$TAG" "$VERSION" "$ARCHIVE" <<'PY'
import hashlib, json, sys
from pathlib import Path

out, tag, version, archive_name = sys.argv[1:]
out = Path(out)
lock = json.load(open("upstream-data.lock.json", encoding="utf-8"))
allow = json.load(open("configs/voicepacks-allowlist.json", encoding="utf-8"))
asset = allow["assets"][0]
locked = lock["assets"][0]
archive = out / archive_name
data = archive.read_bytes()
sha = hashlib.sha256(data).hexdigest()
size = len(data)
if asset.get("id") != "espeak-data" or asset.get("archive") != archive_name:
    raise SystemExit("allowlist archive/id mismatch")
if locked.get("id") != "espeak-data" or locked.get("archive") != archive_name:
    raise SystemExit("lock archive/id mismatch")
if not (sha == asset.get("sha256") == locked.get("sha256")):
    raise SystemExit(f"built archive sha256 {sha} does not match allowlist/lock pins")
if not (size == asset.get("size") == locked.get("size")):
    raise SystemExit(f"built archive size {size} does not match allowlist/lock pins")
combined = json.loads((out / "voicepacks-manifest.json").read_text(encoding="utf-8"))
if combined.get("engine") != "espeak" or combined.get("tag") != tag or combined.get("asset_version") != version:
    raise SystemExit("voicepacks manifest engine/tag/version mismatch")
if combined.get("source_url") != f"https://github.com/Ravino/voicego-engine-espeak/releases/tag/{tag}":
    raise SystemExit("voicepacks manifest source_url mismatch")
if combined.get("source_revision") != tag:
    raise SystemExit("voicepacks manifest source_revision mismatch")
if combined.get("build_recipe") != "espeak-voice-pack-release-v1":
    raise SystemExit("voicepacks manifest build_recipe mismatch")
per_asset = json.loads((out / f"espeak-data-{version}.manifest.json").read_text(encoding="utf-8"))
if per_asset.get("source_revision") != tag or per_asset.get("build_recipe") != "espeak-voice-pack-release-v1":
    raise SystemExit("per-asset manifest release metadata mismatch")
cat = json.loads((out / "espeak-data-manifest.json").read_text(encoding="utf-8"))["assets"][0]
if cat.get("source_revision") != lock["source"]["source_revision"] or cat.get("source_url") != lock["source"]["source_url"]:
    raise SystemExit("catalog manifest upstream provenance mismatch")
print(f"candidate OK: {archive_name} sha256={sha} size={size}")
PY

echo "voicepacks candidate ready: $OUTDIR"
ls -l "$OUTDIR"
