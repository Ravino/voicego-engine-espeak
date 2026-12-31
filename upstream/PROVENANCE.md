# Vendored classic eSpeak provenance

This directory contains the original source tree used to build the classic
eSpeak library and data for `voicego-engine-espeak`. It is included verbatim
in every engine release archive so recipients can exercise GPL-3.0-or-later
source availability corresponding to the binary.

## Pin

- Upstream project: classic eSpeak (`espeak`), Debian source package
  `espeak 1.48.15+dfsg-4` (dormant upstream; no newer Debian source revision).
- Debian package page:
  `https://snapshot.debian.org/package/espeak/1.48.15+dfsg-4/`
- Source revision: `1.48.15+dfsg-4`

## Inputs (pinned, verified by `tools/voicepacks.py scan`)

| Input | URL | SHA-256 | Size |
|---|---|---|---:|
| orig tarball | `https://snapshot.debian.org/archive/debian/20201230T203527Z/pool/main/e/espeak/espeak_1.48.15%2Bdfsg.orig.tar.gz` | `27b2b012b955e9fcb3edd3b3127ec0f0564a0a62cff64446a52d2c572c59be67` | 2557681 |
| Debian tarball | `https://snapshot.debian.org/archive/debian/20251206T203255Z/pool/main/e/espeak/espeak_1.48.15%2Bdfsg-4.debian.tar.xz` | `c7ea2c593ee005eb0da6aa94c63354accaf3fd23275b8e7d5256e6dcf0eac706` | 41408 |

The tree at `upstream/espeak/` is the merged original source plus the
extracted `debian/` packaging (including `debian/patches/`). Canonical data
payload digest: `source_input_sha256 =
465850c04372b8bee956d933b321ba2d56779defed44d705e56ffb6327e6e551`.

## Build-time patch application

`scripts/build_espeak_native.sh` starts from a clean copy of `src/`, `docs/`,
etc. and applies the Debian patch series in order **except** `sonic` (the
bundled Sonic resampler source is already present in the orig tarball and the
patch is excluded, matching the legacy main-repo recipe):

```
sonic         (NOT applied; bundled sources used)
utf-8-init    applied
fpic          applied
char_cast     applied
path          applied
mbrola-fr4    applied
flags         applied
```

The build uses `AUDIO=none` (no PortAudio/audio backend linked), compiled
data directory `/usr/share/espeak-data`, and builds `libespeak.a` from the
`x_*.o` objects with `-fPIC -fvisibility=hidden`. The wrapper combines those
objects with its own objects into `libespeak_tts.a`.

## Licensing

Classic eSpeak is GPL-3.0-or-later according to `upstream/espeak/debian/copyright`
(copied to `licenses/eSpeak-debian-copyright.txt`), with component exceptions
including Sonic (LGPL-2.1-or-later, full text in `licenses/LGPL-2.1.txt`).
The GPL-3.0 text is in `LICENSE` and `licenses/eSpeak-GPL-3.0.txt`. See
`licenses/NOTICE.txt` for the combined distribution notice.
