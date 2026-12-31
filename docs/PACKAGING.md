# Packaging, build, CI and release notes

This document is the detailed engineering record for the `voicego-engine-espeak`
pilot: how the native library and wrapper are built, how the release bundle
and data asset are produced deterministically, and what the main voicego
repository must pin.

## 1. Layout

```text
include/espeak_tts.h        public C ABI v1 header (sha256 96f07f4d…)
src/ringbuffer.{h,cpp}      8192-byte SPSC ringbuffer + 64 mark queue
src/callback.cpp            libespeak callback + install/call shims
src/espeak_tts.cpp          C++17 wrapper (ABI, catalog, params, markup, streams)
src/espeak_tts_cli.cpp      espeak-tts CLI
scripts/build_espeak_native.sh  patched classic eSpeak -> libespeak.a
scripts/build_ffi.sh        wrapper objects + combined staticlib, .so, CLI
scripts/ffi_c_test.sh       C ABI static/shared smoke, golden, CLI smoke, audits
scripts/package_release.sh  deterministic engine bundle + manifest/sidecar
scripts/gate.sh             full local gate
tools/voicepacks.py         data asset build/package-release/verify/scan
tools/run_golden.py         sequential golden PCM/mark runner
tests/c/abi_smoke.c         C ABI smoke (static and shared)
tests/c/vector_runner.cpp   sequential vector plan runner (18 columns)
tests/vectors/{vectors,golden}.json  19 golden vectors
upstream/espeak/            vendored Debian source tree 1.48.15+dfsg-4
upstream-data.lock.json     data source/asset pin
configs/voicepacks-allowlist.json  data asset allowlist
configs/espeak.example.toml        legacy-compatible plugin config example
contrib/Dockerfile.builder-debian11  pinned Debian 11 builder
```

## 2. Native classic eSpeak build

`scripts/build_espeak_native.sh` copies `upstream/espeak` to a scratch dir,
applies the Debian patch series except `sonic` (bundled `sonic.cpp`), selects
`portaudio19.h` as `portaudio.h` when present, and runs the classic Makefile:

- `AUDIO=none` (no audio backend), `DATADIR=/usr/share/espeak-data`;
- `CXXFLAGS="-O2 -g0 -fno-ident -fPIC -ffile-prefix-map=… -fdebug-prefix-map=… -fmacro-prefix-map=…"`;
- `AR="ar D"` (deterministic archives); `LDFLAGS` with relro/now and
  `--build-id=none`;
- target `libespeak.a` (classic `x_*.o` objects; no `espeak` CLI or audio
  drivers);
- stages `build/native/espeak/lib/libespeak.a` and
  `build/native/espeak/include/espeak/speak_lib.h`.

The static archive is 571546 bytes for the pinned source on Debian 11 amd64.
The wrapper includes `<espeak/speak_lib.h>` only from this staged prefix.

## 3. Wrapper, shared library and CLI

`scripts/build_ffi.sh` compiles `ringbuffer.cpp`, `callback.cpp`,
`espeak_tts.cpp`, `espeak_tts_cli.cpp` with:

```
-std=c++17 -O2 -g0 -fPIC -fvisibility=hidden -fno-ident
-ffile-prefix-map=$ROOT=/espeak-tts
-fdebug-prefix-map=$ROOT=/espeak-tts
-fmacro-prefix-map=$ROOT=/espeak-tts -Wall -Wextra -Wno-unused-parameter
```

Combined static archive: `ar -D -M` MRI with wrapper objects first and
`ADDLIB libespeak.a`; output `dist/lib/libespeak_tts.a` (769672 bytes on
amd64 v0.1.0).

Static C++ runtime link flags (the exact set expected by the main repo
`ENGINE_CONTRACTS["espeak"].link_flags`):

```
-Wl,--push-state,-Bstatic -lstdc++ -lgcc -lgcc_eh -Wl,--pop-state -lm -lpthread -ldl
```

Shared library `dist/lib/libespeak_tts.so` is linked with the same static C++
runtime, `-Wl,--version-script=scripts/espeak_tts.map` (exports only
`espeak_tts_*`, hides everything else), `-Wl,--exclude-libs,ALL`, relro/now,
no build-id. Only `libc`, `libm`, `libpthread`, `linux-vdso` and the dynamic
loader appear in `ldd`; there is no `libespeak`, `libstdc++` or `libgcc_s`
dependency. Maximum referenced glibc symbol version on Debian 11 amd64 is
`GLIBC_2.29` (host floor documented as glibc `2.31`, matching the builder).

`dist/bin/espeak-tts` is linked with the same static flags; it supports
`--data-parent`, `--sound-icons-dir`, `--voice`, `--language`,
`--voice-type`, `--rate/pitch/pitch-range/volume`, punctuation/capitals/
word-gap tokens, `--ssml`, `--spelling`, `--kind`, `--wav`, `--raw`, `--marks`,
`--quiet`, `--list-voices`, `--abi-version`, `--version`.

## 4. Deterministic engine release bundle

`scripts/package_release.sh PLATFORM [TAG] [OUTDIR]` (or
`VERSION PLATFORM [TAG] [OUTDIR]`) validates `VERSION` and the ELF machine of
every object in `libespeak_tts.a` (`amd64` `0x3E`, `arm64` `0xB7`), stages:

```
libespeak_tts.a
libespeak_tts.so
include/espeak_tts.h
espeak-tts
VERSION
README.md CHANGELOG.md LICENSE SHA256SUMS
docs/*.md
licenses/*.txt
configs/espeak.example.toml
upstream/PROVENANCE.md
upstream/espeak/...            (full vendored source for GPL source offer)
```

Permissions (0644 files, 0755 executable/dirs) and mtimes (epoch 0) are
normalized; `SHA256SUMS` is sorted and covers every other staged file. The
archive is built with GNU tar (`--format=gnu --no-recursion --mtime='UTC
1970-01-01' --owner=0 --group=0 --numeric-owner`) and `gzip -n -9`. Outputs:

- `espeak-tts-<version>-<platform>.tar.gz`
- `espeak-tts-<version>-<platform>.tar.gz.sha256`
- `espeak-tts-<version>-<platform>.manifest.json` with `name`, `version`,
  `tag`, `platform`, `archive`, `archive_sha256`, `cxx` (`g++ --version`
  first line), and sorted per-file digests under `files`.

The staticlib/header/CLI/shared-library are the only files consumed by the
main repo resolver (see `docs/INTEGRATION.md`); docs, licenses, config
example, the shared library, CLI and upstream tree are ignored by the
resolver's extraction allowlist (limits: 64 extracted files, 256 MiB/member,
512 MiB total). The full upstream tree in the archive preserves GPL source
availability.

## 5. CI and release workflows

`.github/workflows/ci.yml` (push/PR/manual): builds the pinned Debian 11
builder image and runs `scripts/gate.sh` inside it for `linux-amd64`
(`ubuntu-24.04`) and `linux-arm64` (`ubuntu-24.04-arm`) runners.

`.github/workflows/release.yml` (push tag `v[0-9]*`): checks the tag equals
`v$(cat VERSION)`, runs the gate in the Debian 11 container on both arch
runners, packages `espeak-tts-<version>-linux-<arch>.tar.gz` into
`release-assets/`, byte-compares the archive against the gate's dry-run
archive, uploads artifacts, and creates the GitHub Release once all builds
succeed. Release assets: two tarballs, two `.sha256`, two
`.manifest.json`.

`.github/workflows/voicepacks.yml` (schedule weekly Tue 04:43 UTC + manual
dispatch): scans the dormant upstream pin, verifies the existing
`voicepacks-v1` release when present, or on first publication / reviewed new
pin double-builds the data archive in the Debian 11 container, verifies
allowlist/lock byte parity, packages the complete immutable `voicepacks-vN`
snapshot, and publishes it once. Existing voicepack tags are never modified.
See `docs/VOICE_PACKS.md`.

`contrib/Dockerfile.builder-debian11` pins the Debian 11 slim base digest
(amd64 `sha256:70509c95…`, arm64 `sha256:29e60bc6…` supplied by workflow)
and exact package versions (g++/gcc 10.2.1, binutils 2.35.2, glibc 2.31-13,
libstdc++/libgcc 10.2.1-6, make 4.3, patch 2.7.6, python3 3.9.2, plus pinned
diffutils/findutils/grep/gzip/sed/tar; coreutils comes from the digest-pinned
base image because its amd64/arm64 versions differ by binNMU) so native
binaries and data archives are reproducible.

## 6. Main-repo integration contract (summary)

The full template lives in `docs/INTEGRATION.md`.

- Release: `Ravino/voicego-engine-espeak`, tag `v0.1.0` (annotated; commit
  `9c85bc76e5414b1f76923fab8b3f4e2c7cae5b15`), immutable.
- Engine lock id `espeak-engine`; plugin version `1.1.0`; C ABI name
  `espeak_tts`; header `include/espeak_tts.h` (sha256 `96f07f4d…`); staticlib
  root member `libespeak_tts.a`; normalized layout `lib/libespeak_tts.a`,
  `include/espeak_tts.h`; CLI `espeak-tts`; `runtime_libs` empty;
  `link_flags` = the static C++ flag list above; `min_glibc` `2.31`;
  arches `amd64`, `arm64`.
- Data lock id `espeak-voice-packs`; tag `voicepacks-v1`; asset id
  `espeak-data`; install path `espeak-data`; archive
  `espeak-data-1.0.1.tar.gz`, size `1158638`, sha256
  `08b56656b6ea1b39baca3ce74a32c2cc6e3a690a7349a6f62aa1524e2498c2bb`;
  recipe `espeak-voice-pack-release-v1`; source URL
  `https://github.com/Ravino/voicego-engine-espeak/releases/tag/voicepacks-v1`.
- Plugin config schema unchanged; remove runtime `libespeak.so.1` requirement
  and bundled `lib/libespeak.so.1` for the real backend; keep stub backend and
  frozen legacy versions/tests.

## 7. Local verification and sanitizers

Run inside the Debian 11 container (or any glibc 2.31+ host):

```sh
docker build -f contrib/Dockerfile.builder-debian11 -t voicego-engine-espeak-builder:amd64 .
docker run --rm --user "$(id -u):$(id -g)" \
    --mount type=bind,src="$PWD",dst=/work -w /work \
    -e TMPDIR=/work/tmp voicego-engine-espeak-builder:amd64 ./scripts/gate.sh
```

`scripts/gate.sh` covers native build, deterministic data double build,
release package/verify/scan, C ABI static+shared smoke, golden vectors, CLI
smoke, exported-symbol/ldd audit, deterministic engine bundle double build,
and Python tests. Additional manual checks (`valgrind --leak-check=full`
against `abi_smoke_static`/CLI, optional `-fsanitize=address` wrapper build)
are documented in `docs/QUALITY.md`.
