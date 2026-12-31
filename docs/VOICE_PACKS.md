# Voice packs and data assets

The classic eSpeak speech data (`espeak-data`: `phondata`, `phonindex`,
`phontab`, `phondata-manifest`, `intonations`, `*_dict`, `voices/`) is
distributed separately from the engine binary as a deterministic, immutable
data release.

## Current asset

| Field | Value |
|---|---|
| Asset id / install path | `espeak-data` |
| Asset version | `1.0.1` |
| Release tag | `voicepacks-v1` |
| Archive | `espeak-data-1.0.1.tar.gz` |
| SHA-256 | `08b56656b6ea1b39baca3ce74a32c2cc6e3a690a7349a6f62aa1524e2498c2bb` |
| Size | `1158638` bytes |
| Payload | 275 files, 2144631 bytes, archive root is the payload |
| Layout validator | `espeak_data` |
| Runtime key | `voice_data_path` (parent directory of installed `espeak-data/`) |
| Recipe | `espeak-classic-data-build-v1` |
| License | `GPL-3.0-or-later` |
| Upstream source | Debian snapshot `espeak 1.48.15+dfsg-4` (orig + debian tar) |

The archive is byte-identical to the classic eSpeak data asset already pinned
in voicego. At runtime the engine's `voice_data_path` points at the parent
directory of the installed `espeak-data/` directory.

## Pipeline (`tools/voicepacks.py`)

`tools/voicepacks.py` is self-contained (Python 3.9+ standard library only)
and replaces the legacy main-repo `build_espeak_data_asset.py` and
`data_asset_common.py` for the external repo.

Source inputs are vendored under `upstream/espeak/` (merged upstream source
plus `debian/patches/`). Build extracts the classic `espeak-data/` payload,
validates the expected tree, normalises file order/modes/timestamps, and
writes a deterministic gzip stream (`mtime=0`, uid/gid 0, `gzip -n -9`
equivalent). `source_input_sha256` covers the canonical payload manifest
(`465850c04372b8bee956d933b321ba2d56779defed44d705e56ffb6327e6e551`).

Subcommands:

```sh
# Build archive + catalog manifest into a directory.
python3 tools/voicepacks.py build \
    --input upstream/espeak --out-dir build/data-assets/espeak \
    --asset-version 1.0.1 \
    --source-url "https://snapshot.debian.org/package/espeak/1.48.15+dfsg-4/" \
    --source-revision "1.48.15+dfsg-4"

# Build the immutable release snapshot set.
python3 tools/voicepacks.py package-release \
    --out-dir build/data-assets/espeak \
    --release-dir build/release-voicepacks \
    --tag voicepacks-v1 --asset-version 1.0.1

# Verify archive bytes, sidecar, catalog/per-asset/combined manifests,
# SHA256SUMS union, payload layout, and (optionally) deterministic rebuild.
python3 tools/voicepacks.py verify \
    --release-dir build/release-voicepacks \
    --asset-version 1.0.1 --rebuild-input upstream/espeak

# Validate the dormant pin and report whether anything changed.
python3 tools/voicepacks.py scan
```

### Release assets (`voicepacks-v1`)

- `espeak-data-1.0.1.tar.gz`
- `espeak-data-1.0.1.tar.gz.sha256` — exact bytes
  `<sha256>  espeak-data-1.0.1.tar.gz\n`
- `espeak-data-manifest.json` — catalog-side asset manifest (upstream source
  URL/revision/recipe, payload stats, digest/size)
- `espeak-data-1.0.1.manifest.json` — per-asset release manifest (release
  tag metadata, digest/size, payload stats, license)
- `voicepacks-manifest.json` — combined release manifest (`engine: espeak`,
  `tag: voicepacks-v1`, `asset_version: 1.0.1`, source URL
  `.../releases/tag/voicepacks-v1`, recipe `espeak-voice-pack-release-v1`,
  asset list)
- `SHA256SUMS` — sorted digests of every other release file (not itself)

## Scan, cadence, and pin policy

Classic eSpeak is **dormant**: Debian's last source revision is
`1.48.15+dfsg-4`; there is no upstream release stream to follow. The scan
therefore validates the committed pins and exits without publishing:

- `upstream-data.lock.json` pins source input URLs, SHA-256 and sizes,
  `source_input_sha256`, active asset version, release tag and asset digest.
- `configs/voicepacks-allowlist.json` permits only `espeak-data` archive
  names matching `^espeak-data-[0-9]+\.[0-9]+\.[0-9]+\.tar\.gz$` and pins the
  unchanged catalog metadata.
- `tools/voicepacks.py scan` recomputes the source digest from
  `upstream/espeak/`, compares against the lock/allowlist, and reports
  `changed:false, status:"no-changes"` when nothing moved. It writes nothing.

Workflow cadence (`.github/workflows/voicepacks.yml`):

- **Scheduled** weekly (Tuesday 04:43 UTC) plus **manual dispatch**
  (`dry_run` input available). With nothing changed and the desired release
  present, the run verifies and exits `0` without touching the release.
- A new source pin is **never auto-published**. Changing the vendored tree,
  `upstream-data.lock.json`, or the allowlist requires a reviewed commit.
  The workflow builds the candidate twice and fails if bytes differ from the
  pinned digest or from the allowlist; if the committed pin/allowlist match,
  a missing `voicepacks-vN` tag triggers deterministic double-build,
  `verify`, and one-time publication of the complete release snapshot.
- Tags `voicepacks-vN` and their release assets are **immutable**. New data
  versions create a new `voicepacks-vN` snapshot tag and include unchanged
  archives from the prior snapshot; existing tags are never re-uploaded or
  modified. The workflow treats an existing tag as read-only and validates
  its assets instead of editing them.
- Optional downstream notification: if a `VOICEGO_DISPATCH_TOKEN` repository
  secret is configured, a successful publication dispatches a
  `voicepack-release` event to `Ravino/voicego`; polling/release watch is the
  primary mechanism and the dispatch is best-effort.

## Adding a new data version

1. Commit the reviewed upstream source update under `upstream/espeak/` and
   update `upstream-data.lock.json` (`source_input_sha256`, `active_asset_version`,
   `assets`, `source_revision`/`source_url`, and a new `release_tag` such as
   `voicepacks-v2`).
2. Update `configs/voicepacks-allowlist.json` with the new version/archive
   name and (only after double-build) the new digest/size/catalog metadata.
3. Run `scripts/gate.sh`; then dispatch the voicepacks workflow (or merge and
   wait for schedule). The workflow rebuilds twice, verifies byte identity,
   and publishes the new immutable snapshot tag.
4. Pin the new tag/digest in the voicego main repository via the normal
   reviewed lock update; old `voicepacks-v1` remains available unchanged.
