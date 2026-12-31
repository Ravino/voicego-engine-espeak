#!/usr/bin/env bash
# Build the classic eSpeak 1.48.15 static library (libespeak.a) from the pinned
# Debian source tree into a prefix containing include/ and lib/.
#
# Audio backends are disabled (AUDIO=none: the wrapper consumes PCM through
# libespeak's retrieval callback).  Debian patches are applied in series order
# except the "sonic" patch, which would introduce an external libsonic
# dependency; the bundled upstream sonic.cpp is compiled into the library
# instead.  The staged source is copied first and never modified in place.
set -euo pipefail

usage() {
    cat <<'EOF'
usage: build_espeak_native.sh --source DIR --stage DIR [options]

  --source DIR               staged Debian espeak source root (contains src/Makefile
                             and debian/patches/series)
  --stage DIR                output prefix (include/, lib/libespeak.a)
  --work-dir DIR             scratch build directory (default: under build/)
  --source-date-epoch SEC    reproducible epoch (default: 0)
  --jobs N                   parallel make jobs (default: nproc)
  --keep-work                keep the scratch work directory
  --force                    allow a non-empty --stage (existing files replaced)
EOF
}

die() { echo "build_espeak_native.sh: error: $*" >&2; exit 1; }
log() { echo "build_espeak_native.sh: $*" >&2; }

SOURCE=""
STAGE=""
WORK_DIR=""
JOBS="$(nproc 2>/dev/null || echo 2)"
EPOCH="${SOURCE_DATE_EPOCH:-0}"
KEEP_WORK=0
FORCE=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        --source) SOURCE="${2:-}"; shift 2 ;;
        --stage) STAGE="${2:-}"; shift 2 ;;
        --work-dir) WORK_DIR="${2:-}"; shift 2 ;;
        --source-date-epoch) EPOCH="${2:-}"; shift 2 ;;
        --jobs) JOBS="${2:-}"; shift 2 ;;
        --keep-work) KEEP_WORK=1; shift ;;
        --force) FORCE=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown argument: $1" ;;
    esac
done

[ -n "$SOURCE" ] || die "--source is required"
[ -n "$STAGE" ] || die "--stage is required"
[ -d "$SOURCE" ] || die "source directory does not exist: $SOURCE"
case "$EPOCH" in (''|*[!0-9]*) die "--source-date-epoch must be a non-negative integer: $EPOCH" ;; esac
case "$JOBS" in (''|*[!0-9]*) die "--jobs must be a positive integer: $JOBS" ;; esac
[ "$JOBS" -gt 0 ] || die "--jobs must be positive"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

SRC="$SOURCE"
if [ ! -f "$SRC/src/Makefile" ] && [ -f "$SRC/espeak/src/Makefile" ]; then
    SRC="$SOURCE/espeak"
fi
[ -f "$SRC/src/Makefile" ] || die "no classic espeak src/Makefile under $SOURCE"
[ -f "$SRC/src/speak_lib.h" ] || die "source lacks src/speak_lib.h: $SRC"
[ -f "$SRC/debian/patches/series" ] || die "source lacks debian/patches/series: $SRC"

STAGE="$(python3 -I -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$STAGE")"
if [ -e "$STAGE" ] && [ ! -d "$STAGE" ]; then
    die "stage path exists and is not a directory: $STAGE"
fi
if [ -d "$STAGE" ] && [ -n "$(ls -A "$STAGE" 2>/dev/null)" ] && [ "$FORCE" -ne 1 ]; then
    die "stage directory must be absent or empty (use --force to replace): $STAGE"
fi

if [ -z "$WORK_DIR" ]; then
    TMP_BASE="$REPO_ROOT/build/native-work"
    mkdir -p "$TMP_BASE"
    WORK_DIR="$(mktemp -d "$TMP_BASE/espeak-native.XXXXXX")"
    CLEAN_WORK=1
else
    WORK_DIR="$(python3 -I -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$WORK_DIR")"
    mkdir -p "$WORK_DIR"
    CLEAN_WORK=0
fi
if [ "$KEEP_WORK" -eq 1 ]; then CLEAN_WORK=0; fi

cleanup() {
    if [ "$CLEAN_WORK" -eq 1 ] && [ -n "${WORK_DIR:-}" ]; then
        rm -rf -- "$WORK_DIR"
    fi
}
trap cleanup EXIT

SRC_COPY="$WORK_DIR/espeak"
rm -rf -- "$SRC_COPY"
mkdir -p "$SRC_COPY"
cp -a "$SRC/." "$SRC_COPY/"
rm -rf -- "$SRC_COPY/.git"

# Apply Debian patches in series order, skipping "sonic" (bundled sonic.cpp).
SERIES="$SRC_COPY/debian/patches/series"
while IFS= read -r patch_name; do
    patch_name="${patch_name%%#*}"
    patch_name="$(printf '%s' "$patch_name" | tr -d '[:space:]')"
    [ -n "$patch_name" ] || continue
    if [ "$patch_name" = "sonic" ]; then
        log "skipping Debian sonic patch to keep the runtime self-contained"
        continue
    fi
    patch_file="$SRC_COPY/debian/patches/$patch_name"
    [ -f "$patch_file" ] || die "missing Debian patch: $patch_file"
    if patch -d "$SRC_COPY" -p1 -R --dry-run --batch --force <"$patch_file" >/dev/null 2>&1; then
        continue
    fi
    patch -d "$SRC_COPY" -p1 --forward --batch --no-backup-if-mismatch <"$patch_file" \
        || die "Debian patch failed: $patch_name"
done <"$SERIES"

if [ -f "$SRC_COPY/src/portaudio19.h" ]; then
    cp -f -- "$SRC_COPY/src/portaudio19.h" "$SRC_COPY/src/portaudio.h"
fi

COMMON_FLAGS="-O2 -g0 -fno-ident -fPIC -ffile-prefix-map=$SRC_COPY=/espeak -fdebug-prefix-map=$SRC_COPY=/espeak -fmacro-prefix-map=$SRC_COPY=/espeak"
LINK_FLAGS="-Wl,--as-needed -Wl,-z,relro -Wl,-z,now -Wl,--build-id=none"
export SOURCE_DATE_EPOCH="$EPOCH"
export LC_ALL=C LANG=C TZ=UTC

make -C "$SRC_COPY/src" -j "$JOBS" \
    CXX="${CXX:-g++}" \
    AR="${AR:-ar} D" \
    AUDIO=none \
    DATADIR=/usr/share/espeak-data \
    CXXFLAGS="$COMMON_FLAGS" \
    LDFLAGS="$LINK_FLAGS" \
    libespeak.a

BUILT="$SRC_COPY/src/libespeak.a"
[ -f "$BUILT" ] || die "built static library not found: $BUILT"

mkdir -p "$STAGE/lib" "$STAGE/include/espeak"
rm -f -- "$STAGE/lib/libespeak.a"
cp -f -- "$BUILT" "$STAGE/lib/libespeak.a"
cp -f -- "$SRC_COPY/src/speak_lib.h" "$STAGE/include/espeak/speak_lib.h"
chmod 0644 "$STAGE/lib/libespeak.a" "$STAGE/include/espeak/speak_lib.h"

log "staged classic espeak static archive in $STAGE"
