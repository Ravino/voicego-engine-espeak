# Main voicego repository integration contract

This is the engine-repo side of ADR-0024 Phase 1. It records exactly what the
main `Ravino/voicego` repository consumes from the releases of this repo.
Paths in commands below are relative to the main voicego repo.

## 1. Pinned releases

| Item | Value |
|---|---|
| Source repo | `Ravino/voicego-engine-espeak` |
| Engine release tag | `v0.1.0` (annotated; immutable) |
| Engine version | `0.1.0` (`VERSION`) |
| Data release tag | `voicepacks-v1` (immutable snapshot) |
| Data asset version | `1.0.1` |

Engine release assets:

- `espeak-tts-0.1.0-linux-amd64.tar.gz`, `.sha256`, `.manifest.json`
- `espeak-tts-0.1.0-linux-arm64.tar.gz`, `.sha256`, `.manifest.json`

Data release assets (`voicepacks-v1`):

- `espeak-data-1.0.1.tar.gz` (sha256
  `08b56656b6ea1b39baca3ce74a32c2cc6e3a690a7349a6f62aa1524e2498c2bb`, size
  `1158638`)
- `espeak-data-1.0.1.tar.gz.sha256`
- `espeak-data-manifest.json`
- `espeak-data-1.0.1.manifest.json`
- `voicepacks-manifest.json`
- `SHA256SUMS`

Verified v0.1.0 release artifact digests/sizes (tag commit
`9c85bc76e5414b1f76923fab8b3f4e2c7cae5b15`):

| Platform | Archive | SHA-256 | Size (bytes) |
|---|---|---|---:|
| amd64 | `espeak-tts-0.1.0-linux-amd64.tar.gz` | `96f9e75cd88934bcef04ff99bbabf7e4b2a297abb4f0fff5a4b900a288765fb2` | 3870106 |
| arm64 | `espeak-tts-0.1.0-linux-arm64.tar.gz` | `06aa9caf763fb7976f83df8967c81bb66865668931e3d7d7d818098cc4bc1503` | 3869833 |

The data release `voicepacks-v1` was published from the same commit (release
target `9c85bc76e5414b1f76923fab8b3f4e2c7cae5b15`).

## 2. Engine contract (`ENGINE_CONTRACTS["espeak"]`)

`scripts/engine_contracts.py` already defines the Phase 0 static C++ contract
for `espeak` with `c_name = "espeak_tts"` and `link_flags =
STATIC_CXX_LINK_FLAGS`. Required values consumed by
`pin_engine_release.py`, `engine_staticlib_audit.py`,
`resolve_plugin_inputs.py`, and `scripts/build_native_bundles_container.sh`:

- `c_name`: `espeak_tts`
- `header`: `include/espeak_tts.h`
  (sha256 `96f07f4d7640d4f08fbcfeb6995cb36ff053996869a80ca7a1bdac5a76df1bda`)
- `staticlib_candidates`: `("libespeak_tts.a", "lib/libespeak_tts.a")`
- `staticlib_out`: `libespeak_tts.a`
- `runtime_libs`: `()` (empty; no bundled shared runtime)
- `link_flags`: `("-Wl,--push-state,-Bstatic", "-lstdc++", "-lgcc", "-lgcc_eh", "-Wl,--pop-state", "-lm", "-lpthread", "-ldl")`
- `licenses`: root `LICENSE`; `licenses_prefix`: `licenses/`;
  `licenses_suffix`: `(".txt", ".md")` (stages `licenses/NOTICE.txt`,
  `licenses/LGPL-2.1.txt`, `licenses/eSpeak-GPL-3.0.txt`,
  `licenses/eSpeak-debian-copyright.txt`)
- `dicts_prefix`/`dicts_suffix`: empty
- C ABI: major `1`, minor `0`; version string `0.1.0`; native sample rate
  `22050` Hz; min glibc `2.31`; arches `amd64`, `arm64`

The resolver extracts only the header, `libespeak_tts.a`, root `LICENSE`, and
`licenses/*.txt` (<=64 files); `libespeak_tts.so`, `espeak-tts`,
`upstream/espeak/**`, docs and configs are present in the archive but never
extracted or linked.

## 3. Lock entries for `plugins/upstreams.lock.json`

### `espeak-engine` (kind `engine`)

```json
{
  "artifact_source": "upstream",
  "asset_watch": "all",
  "build_recipe_id": "espeak-engine-release-v1",
  "commit": "9c85bc76e5414b1f76923fab8b3f4e2c7cae5b15",
  "engine": {
    "c_abi": {"major": 1, "minor": 0},
    "header_sha256": "96f07f4d7640d4f08fbcfeb6995cb36ff053996869a80ca7a1bdac5a76df1bda",
    "min_glibc": "2.31",
    "name": "espeak",
    "supported_arches": ["amd64", "arm64"],
    "version": "0.1.0"
  },
  "expected_artifacts": [
    {
      "arch": "amd64",
      "archive": "espeak-tts-0.1.0-linux-amd64.tar.gz",
      "id": "espeak-engine-amd64",
      "sha256": "96f9e75cd88934bcef04ff99bbabf7e4b2a297abb4f0fff5a4b900a288765fb2",
      "size": 3870106,
      "url": "https://github.com/Ravino/voicego-engine-espeak/releases/download/v0.1.0/espeak-tts-0.1.0-linux-amd64.tar.gz"
    },
    {
      "arch": "arm64",
      "archive": "espeak-tts-0.1.0-linux-arm64.tar.gz",
      "id": "espeak-engine-arm64",
      "sha256": "06aa9caf763fb7976f83df8967c81bb66865668931e3d7d7d818098cc4bc1503",
      "size": 3869833,
      "url": "https://github.com/Ravino/voicego-engine-espeak/releases/download/v0.1.0/espeak-tts-0.1.0-linux-arm64.tar.gz"
    }
  ],
  "id": "espeak-engine",
  "kind": "engine",
  "license": "GPL-3.0-or-later (clean-room wrapper, classic eSpeak libespeak and bundled source; Sonic LGPL-2.1-or-later)",
  "notes": "Pinned classic eSpeak 1.48.15 external engine release consumed by cmd/voicego-engine-espeak; artifacts are upstream GitHub release tarballs. The resolver stages only the header, libespeak_tts.a, licenses and top-level LICENSE; libespeak_tts.so, the CLI executable, docs and the vendored upstream source tree are never extracted or linked. Static C++ runtime link flags per engine_contracts.py; no bundled libespeak/libstdc++ runtime. Classic espeak-data is delivered separately as the espeak-voice-packs data asset.",
  "ref": "v0.1.0",
  "release_tag_pattern": "^v[0-9]+\\.[0-9]+\\.[0-9]+(?:[-+][A-Za-z0-9.-]+)?$",
  "repo": "Ravino/voicego-engine-espeak",
  "source_url": "https://github.com/Ravino/voicego-engine-espeak/releases/tag/v0.1.0",
  "track_latest": true,
  "watched": "releases"
}
```

### `espeak-voice-packs` (kind `data`)

```json
{
  "artifact_source": "upstream",
  "asset_watch": "pinned-only",
  "build_recipe_id": "espeak-voice-pack-release-v1",
  "expected_artifacts": [
    {
      "archive": "espeak-data-1.0.1.tar.gz",
      "id": "espeak-data",
      "sha256": "08b56656b6ea1b39baca3ce74a32c2cc6e3a690a7349a6f62aa1524e2498c2bb",
      "size": 1158638,
      "url": "https://github.com/Ravino/voicego-engine-espeak/releases/download/voicepacks-v1/espeak-data-1.0.1.tar.gz"
    }
  ],
  "id": "espeak-voice-packs",
  "kind": "data",
  "license": "GPL-3.0-or-later (classic espeak data; metadata only, no gate)",
  "notes": "Pinned classic eSpeak data published by Ravino/voicego-engine-espeak as immutable voicepacks-vN snapshot releases; consumed as the espeak-data schema-2 catalog asset installed under the espeak engine voice_data_path.",
  "ref": "voicepacks-v1",
  "release_tag_pattern": "^voicepacks-v[0-9]+$",
  "repo": "Ravino/voicego-engine-espeak",
  "source_url": "https://github.com/Ravino/voicego-engine-espeak/releases/tag/voicepacks-v1",
  "track_latest": true,
  "watched": "releases"
}
```

`configs/data-auto-bump-allowlist.json` already contains the matching espeak
entry (`engine_lock_entry: espeak-engine`, `entry_id: espeak-voice-packs`,
`repo: Ravino/voicego-engine-espeak`, `tag: voicepacks-v1`, `version: 1.0.1`,
`recipe: espeak-voice-pack-release-v1`). The catalog metadata constants in
`scripts/plugin_catalog_metadata.py` already resolve to the `voicepacks-v1`
tag URL/revision and asset version `1.0.1`; the catalog data asset
(`espeak-data`, install path `espeak-data`, layout validator `espeak_data`,
runtime key `voice_data_path`, license `GPL-3.0-or-later`) is unchanged apart
from its release source metadata.

## 4. Plugin `cmd/voicego-engine-espeak` migration (main repo)

- `pluginVersion` 1.0.4 → **1.1.0**.
- Replace cgo `backend_real.go` + `callback.c` + `ringbuffer.*` with a thin
  `native.go` cgo link against the normalized `libespeak_tts.a` and header
  `include/espeak_tts.h`; use `link_flags` from the contract. Drop the
  legacy native build from `scripts/build_espeak_native.sh` (or freeze it as
  legacy-only) and remove the `libespeak.so.1` runtime requirement/bundle.
- Port wrapper config/params unchanged: legacy config keys (`voice_data_path`,
  `default_voice`, `default_language`, `buflen_ms`, `word_gap`,
  `punctuation`, `capitals`, `capital_pitch_rise`, `pitch_range_baseline`,
  `sound_icons_dir`, `rate_min/normal/max`) map to `espeak_tts_config`; stub
  backend, plugin config schema and `PluginVersion` field name remain.
- Keep catalog/voice-list behavior and existing plugin conformance/params/
  prosody tests; golden vectors in this repo pin exact PCM/marks against the
  legacy plugin.
- Remove `espeak-native-source` and `espeak-data` build branches from the new
  external-engine paths; keep frozen legacy entries/scripts and
  `install-linux.sh`/`install_contract_test.sh`, W6 bundle tests, and
  `scripts/build_espeak_plugin_bundle.py` behavior for older frozen versions.
- Update `build-revisions.json`, metadata provenance/recipe/templates,
  planner/assemble/verify/data-assets mappings and tests per ADR-0024
  Phase 1. All main-repo edits are outside this repository's scope and must
  be done by the main-repo workstream.
