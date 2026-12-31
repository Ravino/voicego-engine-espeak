# voicego-engine-espeak

Clean-room C++17 TTS engine wrapper around classic **eSpeak 1.48.15**
(Debian snapshot `1.48.15+dfsg-4`), packaged as a stable C ABI v1 static
library, CLI, and separate data asset for the voicego speech server.

This repository is the pilot external standard engine from
[ADR-0024](https://github.com/Ravino/voicego/blob/main/docs/adr/0024-external-standard-engines.md).
It owns the classic eSpeak native library, the wrapper semantics previously
implemented in `cmd/voicego-engine-espeak`, and the deterministic
`espeak-data` data pack.

## Contents

- `include/espeak_tts.h` — public C ABI v1 (`espeak_tts_*`).
- `src/` — wrapper (`espeak_tts.cpp`), eSpeak callback/ringbuffer bridge
  (`callback.cpp`, `ringbuffer.*`) and `espeak-tts` CLI.
- `upstream/espeak/` — vendored Debian source tree for classic eSpeak
  `1.48.15+dfsg-4` with its `debian/patches/` series.
- `scripts/` — native eSpeak build, staticlib/shared-lib/CLI build, C ABI and
  CLI tests, deterministic engine release packaging, and the local gate.
- `tools/voicepacks.py` — deterministic `espeak-data` builder, release
  packager, verifier, and dormant upstream scanner.
- `tools/run_golden.py`, `tests/vectors/` — PCM/mark golden parity vectors
  captured from the legacy Go plugin.
- `docs/` — ABI, packaging, voice packs, provenance, quality, and main-repo
  integration contract.
- `configs/` — example plugin configuration and voicepack allowlist.

## Releases

- Engine release **`v0.1.0`**:
  - `espeak-tts-0.1.0-linux-amd64.tar.gz` and `.sha256`,
    `.manifest.json`
  - `espeak-tts-0.1.0-linux-arm64.tar.gz` and `.sha256`,
    `.manifest.json`
  - Each archive contains only staticlib, optional shared lib, header, CLI,
    docs, licenses, config example, VERSION, and the vendored eSpeak source
    tree for GPL source availability.
- Data release **`voicepacks-v1`** (immutable snapshot):
  - `espeak-data-1.0.1.tar.gz`
  - `espeak-data-1.0.1.tar.gz.sha256`
  - `espeak-data-manifest.json`, `espeak-data-1.0.1.manifest.json`
  - `voicepacks-manifest.json`, `SHA256SUMS`

The data archive is byte-identical to the classic eSpeak data asset already
used by voicego:
`sha256 08b56656b6ea1b39baca3ce74a32c2cc6e3a690a7349a6f62aa1524e2498c2bb`,
size `1158638` bytes.

## Build locally

The supported builder is Debian 11 (glibc 2.31) with pinned packages; see
`docs/PACKAGING.md` and `contrib/Dockerfile.builder-debian11`.

```sh
# Build classic eSpeak + wrapper and run the full gate.
./scripts/gate.sh
```

Individual steps:

```sh
./scripts/build_ffi.sh --rebuild-native   # produces dist/
./scripts/ffi_c_test.sh                   # C ABI, CLI, golden parity
./scripts/package_release.sh linux-amd64  # deterministic bundle
python3 tools/voicepacks.py build --input upstream/espeak \
    --out-dir build/data-assets/espeak --asset-version 1.0.1
```

## License

The wrapper, combined `libespeak_tts.a`, `libespeak_tts.so`, CLI, and the
classic eSpeak source/data are licensed under **GPL-3.0-or-later**. The
bundled Sonic library used by eSpeak is **LGPL-2.1-or-later**. See `LICENSE`,
`licenses/`, `docs/PROVENANCE.md`, and `upstream/PROVENANCE.md`.
