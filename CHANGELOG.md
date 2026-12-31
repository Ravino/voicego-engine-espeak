# Changelog

## 0.1.0 — 2027-01-01

Initial pilot release of the classic eSpeak external engine repository
(ADR-0024 Phase 1).

- C ABI v1 (`espeak_tts_*`) in `include/espeak_tts.h`, static library
  `libespeak_tts.a` (wrapper + classic libespeak objects), optional shared
  library `libespeak_tts.so`, and `espeak-tts` CLI.
- Clean-room C++17 wrapper reproducing legacy voicego plugin behavior:
  voice/language selection, SSIP wire parameter mapping, SSML/prosody markup,
  punctuation/capitals/spelling/kinds, ringbuffer callback streaming,
  cancellation (including synchronous cancellation), and index marks.
- Vendored classic eSpeak source pin `1.48.15+dfsg-4` from Debian snapshot,
  with provenance and GPL source included in engine release archives.
- Deterministic `tools/voicepacks.py` pipeline and immutable
  `voicepacks-v1` data release with byte-parity
  `espeak-data-1.0.1.tar.gz` (`08b56656…`).
- Golden PCM/mark parity vectors matching the legacy Go plugin, C ABI smoke
  tests against static and shared libraries, CLI smoke tests, linkage/symbol
  audits, deterministic double-build checks, Python tooling tests.
- CI/release workflows built in a pinned Debian 11 container for amd64 and
  arm64; scheduled dormant-source voicepack scan workflow.
