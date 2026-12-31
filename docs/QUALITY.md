# Quality and verification

`scripts/gate.sh` is the single mandatory local gate. It runs inside the
pinned Debian 11 (glibc 2.31) builder container:

1. `scripts/build_ffi.sh --rebuild-native` — rebuilds classic eSpeak from the
   vendored patched source, builds wrapper objects, combines
   `dist/lib/libespeak_tts.a`, links `libespeak_tts.so` and `espeak-tts`.
2. Data asset double build — builds `espeak-data-1.0.1.tar.gz` twice from
   `upstream/espeak`, compares bytes and asserts the catalog SHA-256
   `08b56656…`.
3. Voicepack release package/verify/scan — writes all release files, verifies
   digests/sidecars/manifests/SHA256SUMS/rebuild identity, and confirms
   `scan` reports `changed:false/status:"no-changes"`.
4. `scripts/ffi_c_test.sh` (see below).
5. Deterministic release bundle dry run — packages the host-platform bundle
   twice from separate staging and compares archive bytes.
6. Python tooling tests — `python3 -I -m unittest discover -s tests/python`.

## C ABI/CLI/golden tests

`tests/c/abi_smoke.c` links against **both** `libespeak_tts.a` (static C++
runtime flags) and `libespeak_tts.so` and covers:

- config/params initialisation and struct/argument validation;
- single-engine `BUSY` semantics and re-init after free;
- catalog accessors (`default/en`, `russian/ru`, variant `female3/ru`,
  clean names) and `voices_json`;
- voice/language/voice-type resolution including `VOICE_TYPE` fallback;
- one-shot synthesis, NULL callback, SSML and mark ordering/offsets;
- parameter axes affecting PCM; punctuation/capitals/spelling and
  TEXT/CHAR/KEY/SOUND_ICON kinds;
- unknown voice error;
- stream reuse, callback cancellation, cross-thread
  `espeak_tts_stream_cancel` synchronization and cancel return code.

`tests/c/vector_runner.cpp` + `tools/run_golden.py` run the 19 golden vectors
in `tests/vectors/vectors.json` sequentially on one engine, compare exact
PCM SHA-256 and mark name/offsets against `tests/vectors/golden.json`
(captured from the legacy Go plugin), and also exercise the CLI.

The CLI smoke checks `--abi-version`, `--version`, `--list-voices`, WAV format
(mono S16LE 22050 Hz), `--marks` and SSML synthesis.

## Linkage and symbol audits

`scripts/ffi_c_test.sh` verifies:

- `libespeak_tts.so` exports only `espeak_tts_*` symbols (27 exported);
- its `ldd` closure is limited to `libm`, `libpthread`, `libc`, `linux-vdso`
  and the dynamic loader — no `libespeak`, `libstdc++`, `libgcc_s`;
- static linking of `libespeak_tts.a` needs only the documented static C++
  runtime flags and produces no C++ shared runtime dependency.

`scripts/package_release.sh` additionally checks every ELF object member of
`libespeak_tts.a` matches the requested architecture (`amd64` e_machine
`0x3E`, `arm64` `0xB7`).

## Reproducibility

- Compiler flags include `-O2 -g0 -fno-ident -fPIC
  -ffile-prefix-map=$ROOT=.`, deterministic `ar D` archive mode, fixed
  staging paths, sorted file lists, timestamps normalized to epoch 0, GNU tar
  with `--mtime='UTC 1970-01-01' --owner=0 --group=0 --numeric-owner`, and
  `gzip -n -9`.
- Release bundle packaging is performed twice by the gate and byte-compared.
- The data archive is built twice and compared byte-for-byte against the
  pinned catalog digest; the archive bytes are identical across Python 3.9
  (Debian 11 builder) and newer Python releases.
- The release workflow runs the full gate inside the pinned Debian 11
  container for both arches before assembling release assets.

## Static/shared layout

On Debian 11 (amd64) the gate build produces:

| Artifact | Size (bytes) | SHA-256 |
|---|---:|---|
| `dist/lib/libespeak_tts.a` | 769672 | `7eb6ea0b0ff738edeb24ad6c8b431c133babb48aef263b7a4cacab0526c9bca2` |
| `dist/lib/libespeak_tts.so` | 692168 | `90aa06b8ef9c8f7bbacd3ecfc7b4069d08bbb7dfdcfe99ff64bcd27b05151d16` |
| `dist/bin/espeak-tts` | 1778400 | `e0e1e29387ee821d5a2ade826fe3287bd851e9a5d2cf92290c161c244e995da0` |

The final release archive digests/sizes are recorded in each release's
`.sha256`, `.manifest.json`, and the main-repo lock entries
(`docs/INTEGRATION.md`).

## Valgrind

Host `valgrind --leak-check=full --errors-for-leak-kinds=definite` results:

- `dist/bin/espeak-tts --data-parent build/test-data --quiet -- "Hello world"`
  — exit `0`, no memory errors and no definite leaks.
- `build/abi_smoke_static build/test-data tests/fixtures/icons` — the wrapper
  allocates/frees cleanly, but classic eSpeak's `LoadSoundFile` leaves two
  one-time allocations when a SOUND_ICON clip is loaded (`57` bytes for the
  filename and `5336` bytes for the clip data; see upstream
  `src/readclause.cpp`, where `LoadSoundFile2()` reallocates
  `soundicon_tab[ix].filename` using the loop index instead of the chosen
  `slot`, and termination does not free the sound icon table). This is
  upstream classic eSpeak behavior, affects only processes using sound icon
  clips, and does not grow per repetition of the same clip name.

## Known limits

- Golden PCM parity is defined for one engine used sequentially (matching the
  legacy plugin); a fresh engine per utterance can differ from the second and
  later utterances of a sequence due to classic eSpeak internal state.
- arm64 build, golden vectors and release bundle are validated by the
  CI/release workflow on the native arm64 Debian 11 container; only the amd64
  gate is runnable on the amd64 development host.
- `espeak-data` is a dormant upstream; no automatic upstream bump is possible.
