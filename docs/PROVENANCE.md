# Provenance and licensing

## Wrapper and packaging

`voicego-engine-espeak` is a clean-room C++17 wrapper, C ABI, CLI, build
and packaging tooling written for voicego under ADR-0024. It links against
classic eSpeak through the public `espeak/speak_lib.h` API and reproduces the
legacy `cmd/voicego-engine-espeak` behavior. Wrapper code and packaging are
licensed GPL-3.0-or-later (compatible with the GPL-3.0-or-later classic eSpeak
library and data it is combined with).

## Classic eSpeak

- Source pin: Debian snapshot `espeak 1.48.15+dfsg-4` (orig + Debian tar).
- Original source archive: SHA-256
  `27b2b012b955e9fcb3edd3b3127ec0f0564a0a62cff64446a52d2c572c59be67`,
  size `2557681`.
- Debian packaging archive: SHA-256
  `c7ea2c593ee005eb0da6aa94c63354accaf3fd23275b8e7d5256e6dcf0eac706`,
  size `41408`.
- Full patch/series and build details: `upstream/PROVENANCE.md`.
- The complete vendored source tree (including `debian/patches/` and
  `debian/copyright`) is committed under `upstream/espeak/` and included in
  every engine release archive.
- Classic eSpeak and its data are GPL-3.0-or-later; Sonic is
  LGPL-2.1-or-later. Full texts and notices: `LICENSE`,
  `licenses/eSpeak-GPL-3.0.txt`, `licenses/eSpeak-debian-copyright.txt`,
  `licenses/LGPL-2.1.txt`, `licenses/NOTICE.txt`.

## Data asset

`espeak-data-1.0.1.tar.gz` is rebuilt deterministically from the same pinned
tree (`upstream/espeak/espeak-data`) by `tools/voicepacks.py`. It is
byte-identical to the legacy voicego classic eSpeak data asset:
SHA-256 `08b56656b6ea1b39baca3ce74a32c2cc6e3a690a7349a6f62aa1524e2498c2bb`,
size `1158638`, 275 files / 2144631 payload bytes. Source metadata and
recipe: `espeak-classic-data-build-v1`, source revision `1.48.15+dfsg-4`.

## Legacy plugin parity

Golden vectors were generated offline from the legacy Go plugin
(`/www/voicego/cmd/voicego-engine-espeak`, classic eSpeak real backend) using
the same classic libespeak build and the pinned data asset. No legacy source
code is copied into this repository; behavior was reimplemented from its
documented/tested semantics and verified by PCM/mark agreement.
