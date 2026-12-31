#!/usr/bin/env python3
"""Build, package, verify and scan the classic eSpeak data asset.

Adapted from the voicego main-repository scripts build_espeak_data_asset.py and
data_asset_common.py (recipe espeak-classic-data-build-v1). Only the Python
standard library is used.

Subcommands:
  build            package espeak-data from a source tree/archive
  package-release  write .sha256 / per-asset manifest / voicepacks-manifest / SHA256SUMS
  verify           verify a packaged release directory (and optionally rebuild)
  scan             validate upstream-data.lock.json / allowlist against the
                   pinned source tree; print JSON status (no changes = exit 0)
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import re
import shutil
import stat
import sys
import tarfile
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterable, Optional

REPO_ROOT = Path(__file__).resolve().parent.parent
# Project-local temp root by default (never root /tmp).
_DEFAULT_TMP = REPO_ROOT / "tmp"
_DEFAULT_TMP.mkdir(parents=True, exist_ok=True)
if not os.environ.get("TMPDIR"):
    os.environ["TMPDIR"] = str(_DEFAULT_TMP)
tempfile.tempdir = os.environ["TMPDIR"]

# Mirror internal/pluginmgr/archive limits and asset extractor limits.
MAX_FILES = 4096
MAX_DIRS = 4096
MAX_FILE = 2 << 30
MAX_TOTAL = 2 << 30
MAX_ARCHIVE = 2 << 30
MAX_PATH_LENGTH = 1024
MAX_PATH_COMPONENT = 255

FIXED_MTIME = 0
FILE_MODE = 0o644
DIR_MODE = 0o755

SEMVER_RE = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+(?:[-+][0-9A-Za-z.-]+)?$")
NATIVE_LIB_RE = re.compile(r"\.so(?:\.\d+)*$")


class DataAssetError(Exception):
    """Invalid source layout, unsafe input or packaging failure."""


def fail(message: str) -> None:
    raise DataAssetError(message)


def validate_asset_version(value: str) -> str:
    if not isinstance(value, str) or not SEMVER_RE.match(value):
        fail(f"asset version {value!r} is not a valid semver triple")
    return value


def validate_relpath(name: str, *, is_dir: bool = False) -> str:
    """Validate a canonical relative POSIX path (mirrors archive.ValidatePath)."""
    if not isinstance(name, str) or not name:
        fail("empty member path")
    if len(name.encode("utf-8")) > MAX_PATH_LENGTH:
        fail(f"member path too long ({len(name.encode('utf-8'))} bytes): {name!r}")
    if "\\" in name or "\x00" in name:
        fail(f"member path contains forbidden characters: {name!r}")
    if name.startswith("/") or os.path.isabs(name):
        fail(f"absolute member path: {name!r}")
    parts = name.split("/")
    for comp in parts:
        if comp in ("", ".", ".."):
            fail(f"unsafe member path component in {name!r}")
        if len(comp.encode("utf-8")) > MAX_PATH_COMPONENT:
            fail(f"member path component too long in {name!r}")
    if not is_dir and name.endswith("/"):
        fail(f"file member path ends with slash: {name!r}")
    return name


@dataclass(frozen=True)
class PayloadEntry:
    rel: str
    kind: str  # "file" | "dir"
    path: Path
    size: int


def _reject_native_file(path: Path) -> None:
    name = path.name
    if NATIVE_LIB_RE.search(name):
        fail(f"native library is not allowed in a data asset: {path.name!r}")
    try:
        with path.open("rb") as fh:
            magic = fh.read(4)
    except OSError as exc:
        fail(f"cannot read payload file {path}: {exc}")
    if magic == b"\x7fELF":
        fail(f"ELF/native binary is not allowed in a data asset: {path.name!r}")


def collect_payload(
    src_dir: Path,
    *,
    reject_native: bool = True,
    max_files: int = MAX_FILES,
    max_total: int = MAX_TOTAL,
    max_file: int = MAX_FILE,
) -> list[PayloadEntry]:
    """Inventory one payload tree, rejecting unsafe entries and native libs."""
    root = Path(src_dir)
    try:
        st = os.lstat(root)
    except OSError as exc:
        fail(f"cannot stat payload directory {root}: {exc}")
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISDIR(st.st_mode):
        fail(f"payload path {root} is not a real directory")

    entries: list[PayloadEntry] = []
    files = 0
    dirs = 0
    total = 0

    def walk(dir_path: Path, rel_dir: str) -> None:
        nonlocal files, dirs, total
        try:
            children = sorted(os.scandir(dir_path), key=lambda e: e.name)
        except OSError as exc:
            fail(f"cannot scan payload directory {dir_path}: {exc}")
        for child in children:
            rel = child.name if not rel_dir else f"{rel_dir}/{child.name}"
            validate_relpath(rel, is_dir=True)
            try:
                lst = child.stat(follow_symlinks=False)
            except OSError as exc:
                fail(f"cannot stat payload entry {child.path}: {exc}")
            mode = lst.st_mode
            if stat.S_ISLNK(mode):
                fail(f"payload contains a symlink: {rel}")
            if stat.S_ISDIR(mode):
                dirs += 1
                if dirs > MAX_DIRS:
                    fail(f"payload has more than {MAX_DIRS} directories")
                entries.append(PayloadEntry(rel=rel, kind="dir", path=Path(child.path), size=0))
                walk(Path(child.path), rel)
                continue
            if not stat.S_ISREG(mode):
                fail(f"payload contains a non-regular file: {rel}")
            files += 1
            if files > max_files:
                fail(f"payload has more than {max_files} files")
            size = lst.st_size
            if size > max_file:
                fail(f"payload file {rel} is too large ({size} bytes > {max_file})")
            total += size
            if total > max_total:
                fail(f"payload extracted size exceeds limit ({total} > {max_total} bytes)")
            if reject_native:
                _reject_native_file(Path(child.path))
            entries.append(PayloadEntry(rel=rel, kind="file", path=Path(child.path), size=size))

    walk(root, "")
    entries.sort(key=lambda e: e.rel)
    return entries


def payload_summary(entries: Iterable[PayloadEntry]) -> tuple[int, int]:
    files = 0
    total = 0
    for entry in entries:
        if entry.kind == "file":
            files += 1
            total += entry.size
    return files, total


def payload_digest(payloads: dict[str, list[PayloadEntry]]) -> str:
    """Deterministic digest over selected payloads (logical root + contents)."""
    hasher = hashlib.sha256()
    hasher.update(b"voicego-data-asset-source-v1\0")
    for logical_root in sorted(payloads):
        hasher.update(logical_root.encode("utf-8"))
        hasher.update(b"\0")
        for entry in sorted(payloads[logical_root], key=lambda e: e.rel):
            if entry.kind != "file":
                continue
            hasher.update(entry.rel.encode("utf-8"))
            hasher.update(b"\0")
            hasher.update(str(entry.size).encode("ascii"))
            hasher.update(b"\0")
            fhash = hashlib.sha256()
            try:
                with entry.path.open("rb") as fh:
                    while True:
                        chunk = fh.read(1 << 20)
                        if not chunk:
                            break
                        fhash.update(chunk)
            except OSError as exc:
                fail(f"cannot read payload file {entry.path}: {exc}")
            hasher.update(fhash.digest())
        hasher.update(b"\1")
    return hasher.hexdigest()


def sha256_file(path: Path) -> str:
    hasher = hashlib.sha256()
    try:
        with Path(path).open("rb") as fh:
            while True:
                chunk = fh.read(1 << 20)
                if not chunk:
                    break
                hasher.update(chunk)
    except OSError as exc:
        fail(f"cannot read {path}: {exc}")
    return hasher.hexdigest()


def write_deterministic_tar_gz(
    archive_path: Path,
    entries: list[PayloadEntry],
    *,
    compresslevel: int = 9,
) -> tuple[str, int]:
    """Write a deterministic USTAR tar.gz and return (sha256, byte size).

    Metadata is fixed: sorted members, mtime 0, uid/gid 0, empty owner names,
    0644 files / 0755 dirs, gzip mtime 0 and no stored filename.
    """
    ordered = sorted(entries, key=lambda e: e.rel)
    seen: set[str] = set()
    out = Path(archive_path)
    try:
        out.parent.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        fail(f"cannot create output directory {out.parent}: {exc}")
    fd, tmp_name = tempfile.mkstemp(prefix=f".{out.name}.", suffix=".tmp", dir=str(out.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as raw:
            with gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=FIXED_MTIME, compresslevel=compresslevel) as gz:
                with tarfile.open(fileobj=gz, mode="w|", format=tarfile.USTAR_FORMAT) as tar:
                    for entry in ordered:
                        if entry.rel in seen:
                            fail(f"duplicate tar member {entry.rel!r}")
                        seen.add(entry.rel)
                        if entry.kind == "dir":
                            ti = tarfile.TarInfo(entry.rel)
                            ti.type = tarfile.DIRTYPE
                            ti.mode = DIR_MODE
                            ti.size = 0
                            ti.mtime = FIXED_MTIME
                            ti.uid = ti.gid = 0
                            ti.uname = ti.gname = ""
                            tar.addfile(ti)
                            continue
                        if entry.kind != "file":
                            fail(f"unsupported payload entry kind {entry.kind!r}")
                        ti = tarfile.TarInfo(entry.rel)
                        ti.type = tarfile.REGTYPE
                        ti.mode = FILE_MODE
                        ti.size = entry.size
                        ti.mtime = FIXED_MTIME
                        ti.uid = ti.gid = 0
                        ti.uname = ti.gname = ""
                        try:
                            with entry.path.open("rb") as src:
                                tar.addfile(ti, fileobj=src)
                        except OSError as exc:
                            fail(f"cannot read payload file {entry.path}: {exc}")
        os.chmod(tmp_path, FILE_MODE)
        digest = sha256_file(tmp_path)
        size = tmp_path.stat().st_size
        os.replace(tmp_path, out)
        return digest, size
    except Exception:
        try:
            tmp_path.unlink()
        except OSError:
            pass
        raise


def _normalize_member_name(raw: str, *, is_dir: bool) -> Optional[str]:
    name = raw
    while name.startswith("./"):
        name = name[2:]
    if is_dir:
        name = name.rstrip("/")
    if name in ("", "."):
        return None
    return name


def extract_input_archive(archive_path: Path, dest_dir: Path) -> Path:
    """Safely extract a tar/tar.gz/tar.bz2/xz input archive into dest_dir."""
    src = Path(archive_path)
    try:
        st = os.lstat(src)
    except OSError as exc:
        fail(f"cannot stat input archive {src}: {exc}")
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISREG(st.st_mode):
        fail(f"input archive {src} is not a regular file")
    if st.st_size > MAX_ARCHIVE:
        fail(f"input archive {src} exceeds compressed size limit {MAX_ARCHIVE} bytes")
    dest = Path(dest_dir)
    dest.mkdir(parents=True, exist_ok=True)

    files = 0
    dirs = 0
    total = 0
    seen: dict[str, str] = {}
    try:
        tf = tarfile.open(src, mode="r:*")
    except (tarfile.TarError, OSError) as exc:
        fail(f"cannot open input archive {src}: {exc}")
    with tf:
        try:
            members = tf
            for member in members:
                name = _normalize_member_name(member.name, is_dir=member.isdir())
                if name is None:
                    if member.isdir():
                        continue
                    fail(f"input archive has an empty member name")
                validate_relpath(name, is_dir=member.isdir())
                if name in seen:
                    fail(f"input archive has duplicate entry {name!r}")
                if member.isdir():
                    if member.size != 0:
                        fail(f"input archive directory {name!r} has non-zero size")
                    dirs += 1
                    if dirs > MAX_DIRS:
                        fail(f"input archive has more than {MAX_DIRS} directories")
                    seen[name] = "dir"
                    target = dest.joinpath(*name.split("/"))
                    try:
                        target.mkdir(parents=True, exist_ok=True)
                    except OSError as exc:
                        fail(f"cannot create directory {name!r}: {exc}")
                    continue
                if not (member.isreg() or member.type == tarfile.REGTYPE):
                    fail(f"input archive contains unsupported member type {member.type!r}: {name!r}")
                files += 1
                if files > MAX_FILES:
                    fail(f"input archive has more than {MAX_FILES} files")
                size = member.size
                if size < 0 or size > MAX_FILE:
                    fail(f"input archive file {name!r} exceeds per-file limit")
                total += size
                if total > MAX_TOTAL:
                    fail(f"input archive extracted size exceeds limit {MAX_TOTAL} bytes")
                parent_rel = name.rsplit("/", 1)[0] if "/" in name else ""
                if parent_rel:
                    parent = dest.joinpath(*parent_rel.split("/"))
                    try:
                        parent.mkdir(parents=True, exist_ok=True)
                    except OSError as exc:
                        fail(f"cannot create directory {parent_rel!r}: {exc}")
                    # A parent must not have been a file member.
                    parts = parent_rel.split("/")
                    for i in range(1, len(parts) + 1):
                        prefix = "/".join(parts[:i])
                        if seen.get(prefix) == "file":
                            fail(f"input archive path {prefix!r} is both a file and a directory")
                seen[name] = "file"
                target = dest.joinpath(*name.split("/"))
                try:
                    extracted = tf.extractfile(member)
                    if extracted is None:
                        fail(f"input archive member {name!r} has no data")
                    with extracted, target.open("xb") as out_fh:
                        remaining = size
                        while remaining:
                            chunk = extracted.read(min(1 << 20, remaining))
                            if not chunk:
                                fail(f"input archive member {name!r} is truncated")
                            out_fh.write(chunk)
                            remaining -= len(chunk)
                except FileExistsError:
                    fail(f"input archive path {name!r} collides with an existing directory/file")
                except OSError as exc:
                    fail(f"cannot extract input archive member {name!r}: {exc}")
        except tarfile.TarError as exc:
            fail(f"cannot read input archive {src}: {exc}")
    return dest


def find_candidate_dirs(
    root: Path,
    predicate: Callable[[Path], bool],
    *,
    max_depth: int = 4,
) -> list[Path]:
    """Find candidate data roots at or under root, without following symlinks."""
    matches: list[Path] = []
    stack: list[tuple[Path, int]] = [(Path(root), 0)]
    while stack:
        current, depth = stack.pop()
        try:
            lst = os.lstat(current)
        except OSError as exc:
            fail(f"cannot stat {current}: {exc}")
        if stat.S_ISLNK(lst.st_mode) or not stat.S_ISDIR(lst.st_mode):
            continue
        if predicate(current):
            matches.append(current)
            continue
        if depth >= max_depth:
            continue
        try:
            children = sorted(os.scandir(current), key=lambda e: e.name)
        except OSError as exc:
            fail(f"cannot scan {current}: {exc}")
        for child in reversed(children):
            try:
                cst = child.stat(follow_symlinks=False)
            except OSError as exc:
                fail(f"cannot stat {child.path}: {exc}")
            if stat.S_ISDIR(cst.st_mode) and not stat.S_ISLNK(cst.st_mode):
                stack.append((Path(child.path), depth + 1))
    matches.sort(key=lambda p: (len(p.parts), str(p)))
    return matches


def resolve_input_root(input_path: Path, predicate: Callable[[Path], bool], *, scratch_parent: Path | None = None) -> tuple[Path, Path | None]:
    """Resolve an input directory or archive to one candidate data root.

    Returns (data_root, temp_extract_dir_or_None).  The caller owns cleanup of
    the temporary directory when returned.
    """
    src = Path(input_path)
    try:
        lst = os.lstat(src)
    except OSError as exc:
        fail(f"cannot stat input {src}: {exc}")
    temp_dir: Path | None = None
    if stat.S_ISDIR(lst.st_mode):
        search_root = src
    elif stat.S_ISREG(lst.st_mode):
        temp_dir = Path(tempfile.mkdtemp(prefix="voicego-data-input-", dir=str(scratch_parent) if scratch_parent else None))
        try:
            search_root = extract_input_archive(src, temp_dir)
        except Exception:
            _rmtree(temp_dir)
            raise
    else:
        fail(f"input {src} must be a directory or a regular tar archive")
    try:
        candidates = find_candidate_dirs(search_root, predicate)
        if not candidates:
            fail(f"input {src} does not contain the expected data layout")
        if len(candidates) > 1:
            rel = ", ".join(str(c.relative_to(search_root)) if c != search_root else "." for c in candidates[:4])
            fail(f"input {src} contains multiple candidate data roots: {rel}")
        return candidates[0], temp_dir
    except Exception:
        if temp_dir is not None:
            _rmtree(temp_dir)
        raise


def _rmtree(path: Path) -> None:
    import shutil

    shutil.rmtree(path, ignore_errors=True)


def parse_info_file(path: Path) -> dict[str, str]:
    """Parse a key=value info file with no duplicate keys."""
    p = Path(path)
    try:
        lst = os.lstat(p)
        if stat.S_ISLNK(lst.st_mode) or not stat.S_ISREG(lst.st_mode):
            fail(f"info file {p} is not a regular file")
        raw = p.read_bytes()
    except OSError as exc:
        fail(f"cannot read info file {p}: {exc}")
    if b"\x00" in raw:
        fail(f"info file {p} contains a NUL byte")
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        fail(f"info file {p} is not valid UTF-8: {exc}")
    values: dict[str, str] = {}
    for lineno, line in enumerate(text.splitlines(), 1):
        if not line.strip():
            continue
        if "=" not in line:
            fail(f"info file {p}:{lineno}: expected key=value")
        key, value = line.split("=", 1)
        key = key.strip()
        value = value.strip()
        if not key:
            fail(f"info file {p}:{lineno}: empty key")
        if key in values:
            fail(f"info file {p}:{lineno}: duplicate key {key!r}")
        values[key] = value
    return values


def parse_int_field(info: dict[str, str], key: str, path: Path) -> int:
    if key not in info:
        fail(f"info file {path}: missing {key!r}")
    raw = info[key]
    if not re.fullmatch(r"-?[0-9]+", raw):
        fail(f"info file {path}: {key!r} must be an integer, got {raw!r}")
    return int(raw)


def write_manifest(path: Path, doc: dict) -> None:
    out = Path(path)
    try:
        out.parent.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        fail(f"cannot create manifest directory {out.parent}: {exc}")
    payload = (json.dumps(doc, indent=2, sort_keys=True, ensure_ascii=False) + "\n").encode("utf-8")
    fd, tmp_name = tempfile.mkstemp(prefix=f".{out.name}.", suffix=".tmp", dir=str(out.parent))
    tmp = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(payload)
        os.chmod(tmp, FILE_MODE)
        os.replace(tmp, out)
    except Exception:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise


def load_license_map(path: Path | None) -> dict[str, dict[str, str]]:
    """Load optional per-asset license overrides keyed by asset id."""
    if path is None:
        return {}
    p = Path(path)
    try:
        raw = p.read_text(encoding="utf-8")
        doc = json.loads(raw)
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        fail(f"cannot read license map {p}: {exc}")
    if not isinstance(doc, dict):
        fail(f"license map {p} must be a JSON object keyed by asset id")
    out: dict[str, dict[str, str]] = {}
    for asset_id, value in doc.items():
        if not isinstance(asset_id, str) or not isinstance(value, dict):
            fail(f"license map {p}: entry {asset_id!r} must be an object")
        allowed = {"license", "license_url", "license_class"}
        unknown = set(value) - allowed
        if unknown:
            fail(f"license map {p}: entry {asset_id!r} has unknown keys {sorted(unknown)}")
        cleaned: dict[str, str] = {}
        for key in allowed:
            if key in value:
                if not isinstance(value[key], str) or not value[key].strip():
                    fail(f"license map {p}: {asset_id}.{key} must be a non-empty string")
                cleaned[key] = value[key]
        if "license_class" in cleaned and cleaned["license_class"] not in ("free", "nonfree", "unknown"):
            fail(f"license map {p}: {asset_id}.license_class must be free, nonfree or unknown")
        out[asset_id] = cleaned
    return out



# ---------------------------------------------------------------------------
# Classic eSpeak data asset (recipe espeak-classic-data-build-v1)
# ---------------------------------------------------------------------------
BUILD_RECIPE = "espeak-classic-data-build-v1"
ASSET_ID = "espeak-data"
RELEASE_RECIPE = "espeak-voice-pack-release-v1"
RELEASE_REPO = "Ravino/voicego-engine-espeak"
INSTALL_PATH = "espeak-data"
DEFAULT_ASSET_VERSION = "1.0.1"
DEFAULT_SOURCE_URL = "https://snapshot.debian.org/package/espeak/1.48.15+dfsg-4/"
DEFAULT_SOURCE_REVISION = "1.48.15+dfsg-4"
DEFAULT_LICENSE = {
    "license": "GPL-3.0-or-later",
    "license_class": "free",
    "license_url": "https://www.gnu.org/licenses/gpl-3.0.html",
}

REQUIRED_ROOT_FILES = (
    "phondata",
    "phonindex",
    "phontab",
    "phondata-manifest",
    "intonations",
)


def _top_level(entries: list[PayloadEntry]) -> dict[str, PayloadEntry]:
    roots: dict[str, PayloadEntry] = {}
    for entry in entries:
        if "/" not in entry.rel:
            roots[entry.rel] = entry
    return roots


def validate_espeak_data(payload_dir: Path) -> dict:
    """Validate an ``espeak-data`` payload against espeak_data rules."""
    entries = collect_payload(payload_dir)
    roots = _top_level(entries)
    for name in REQUIRED_ROOT_FILES:
        entry = roots.get(name)
        if entry is None or entry.kind != "file":
            fail(f"espeak-data payload missing required regular file {name!r}")
    has_dict = any(
        e.kind == "file" and e.rel.endswith("_dict") and e.rel != "_dict"
        for e in roots.values()
    )
    if not has_dict:
        fail("espeak-data payload missing a top-level *_dict file")
    voices = roots.get("voices")
    if voices is None or voices.kind != "dir":
        fail("espeak-data payload missing required voices/ directory")
    if not any(e.kind == "file" and e.rel.startswith("voices/") for e in entries):
        fail("espeak-data payload voices/ directory contains no regular files")
    if "espeak-ng-data" in roots:
        fail("espeak-data payload contains forbidden root entry 'espeak-ng-data'")
    files, total = payload_summary(entries)
    return {"entries": entries, "files": files, "bytes": total}


def _is_espeak_root(path: Path) -> bool:
    # Recognise the payload root even when one required marker (phondata or
    # voices/) is missing so validation reports the specific missing entry
    # instead of a generic "layout not found" error.
    phondata = path / "phondata"
    voices = path / "voices"
    has_marker = any(
        (path / name).is_file() and not (path / name).is_symlink()
        for name in REQUIRED_ROOT_FILES
    )
    phondata_ok = phondata.is_file() and not phondata.is_symlink()
    voices_ok = voices.is_dir() and not voices.is_symlink()
    return has_marker and (phondata_ok or voices_ok)


def build_asset(
    *,
    input_path: Path,
    out_dir: Path,
    manifest_out: Path | None,
    asset_version: str,
    source_url: str,
    source_revision: str,
    license_overrides: dict[str, dict[str, str]],
    dry_run: bool = False,
) -> dict:
    validate_asset_version(asset_version)
    if not source_url.strip() or not source_revision.strip():
        fail("source URL and source revision must be non-empty")
    unknown_overrides = sorted(set(license_overrides) - {ASSET_ID})
    if unknown_overrides:
        fail(f"license map contains unknown asset id(s): {', '.join(unknown_overrides)}")
    root, temp_dir = resolve_input_root(Path(input_path), _is_espeak_root)
    try:
        payload = validate_espeak_data(root)
        merged_license = dict(DEFAULT_LICENSE)
        merged_license.update(license_overrides.get(ASSET_ID, {}))
        archive_name = f"{ASSET_ID}-{asset_version}.tar.gz"
        meta = {
            "id": ASSET_ID,
            "kind": "data",
            "asset_version": asset_version,
            "install_path": INSTALL_PATH,
            "archive": archive_name,
            "format": "tar.gz",
            "files": payload["files"],
            "bytes": payload["bytes"],
            "license": merged_license["license"],
            "license_class": merged_license["license_class"],
            "license_url": merged_license["license_url"],
            "source_url": source_url,
            "source_revision": source_revision,
            "build_recipe": BUILD_RECIPE,
            "requires": [],
            "conflicts": [],
            "replaces": [],
            "recommended": True,
        }
        if dry_run:
            preview = dict(meta)
            preview["sha256"] = None
            preview["size"] = None
            return {
                "dry_run": True,
                "schema_version": 1,
                "build_recipe": BUILD_RECIPE,
                "source_url": source_url,
                "source_revision": source_revision,
                "source_input_sha256": None,
                "assets": [preview],
            }

        source_digest = payload_digest({"espeak-data": payload["entries"]})
        out_dir = Path(out_dir)
        archive_path = out_dir / archive_name
        sha256, size = write_deterministic_tar_gz(archive_path, payload["entries"])
        meta["sha256"] = sha256
        meta["size"] = size
        manifest = {
            "schema_version": 1,
            "build_recipe": BUILD_RECIPE,
            "source_url": source_url,
            "source_revision": source_revision,
            "source_input_sha256": source_digest,
            "assets": [meta],
        }
        target_manifest = Path(manifest_out) if manifest_out is not None else Path(out_dir) / "espeak-data-manifest.json"
        write_manifest(target_manifest, manifest)
        return manifest
    finally:
        if temp_dir is not None:
            import shutil

            shutil.rmtree(temp_dir, ignore_errors=True)




RELEASE_MANIFEST_NAME = "voicepacks-manifest.json"
CATALOG_MANIFEST_NAME = "espeak-data-manifest.json"
DEFAULT_TAG = "voicepacks-v1"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_path(path: Path) -> str:
    return sha256_file(path)


def _read_json(path: Path, what: str) -> dict:
    try:
        doc = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        fail(f"cannot read {what} {path}: {exc}")
    if not isinstance(doc, dict):
        fail(f"{what} {path} must be a JSON object")
    return doc


def build_release(
    *,
    out_dir: Path,
    release_dir: Path,
    tag: str = DEFAULT_TAG,
    asset_version: str = DEFAULT_ASSET_VERSION,
) -> dict:
    """Write release sidecars/manifests from a built out_dir archive."""
    out_dir = Path(out_dir)
    release_dir = Path(release_dir)
    archive_name = f"{ASSET_ID}-{asset_version}.tar.gz"
    release_source_url = f"https://github.com/{RELEASE_REPO}/releases/tag/{tag}"
    archive_path = out_dir / archive_name
    catalog_manifest_path = out_dir / CATALOG_MANIFEST_NAME
    catalog_doc = _read_json(catalog_manifest_path, "catalog manifest")
    assets = catalog_doc.get("assets")
    if not isinstance(assets, list) or len(assets) != 1 or not isinstance(assets[0], dict):
        fail("catalog manifest must contain exactly one espeak-data asset")
    asset = assets[0]
    if asset.get("id") != ASSET_ID or asset.get("asset_version") != asset_version:
        fail("catalog manifest asset id/version mismatch")
    if asset.get("archive") != archive_name:
        fail("catalog manifest archive mismatch")
    if not archive_path.is_file() or archive_path.is_symlink():
        fail(f"built archive missing: {archive_path}")
    sha = sha256_path(archive_path)
    size = archive_path.stat().st_size
    if asset.get("sha256") != sha or asset.get("size") != size:
        fail("built archive does not match catalog manifest digest/size")
    release_dir.mkdir(parents=True, exist_ok=True)
    release_archive = release_dir / archive_name
    if release_archive.resolve() != archive_path.resolve():
        shutil.copyfile(archive_path, release_archive)
        os.chmod(release_archive, 0o644)
    # Sidecar: exact "sha  archive" + newline bytes expected by pin_voicepack_release.py.
    sidecar = release_dir / (archive_name + ".sha256")
    sidecar.write_text(f"{sha}  {archive_name}\n", encoding="ascii")
    os.chmod(sidecar, 0o644)
    shutil.copyfile(catalog_manifest_path, release_dir / CATALOG_MANIFEST_NAME)
    os.chmod(release_dir / CATALOG_MANIFEST_NAME, 0o644)
    per_asset = {
        "schema_version": 1,
        "name": ASSET_ID,
        "engine": "espeak",
        "id": ASSET_ID,
        "asset_id": ASSET_ID,
        "kind": "data",
        "asset_version": asset_version,
        "tag": tag,
        "archive": archive_name,
        "format": "tar.gz",
        "sha256": sha,
        "size": size,
        "install_path": INSTALL_PATH,
        "bytes": asset["bytes"],
        "files": asset["files"],
        "license": asset["license"],
        "license_class": asset["license_class"],
        "license_url": asset["license_url"],
        "source_url": release_source_url,
        "source_revision": tag,
        "build_recipe": RELEASE_RECIPE,
        "requires": [],
        "conflicts": [],
        "replaces": [],
        "recommended": True,
    }
    per_asset_name = f"{ASSET_ID}-{asset_version}.manifest.json"
    write_manifest(release_dir / per_asset_name, per_asset)
    combined = {
        "schema_version": 1,
        "name": "espeak-voicepacks",
        "engine": "espeak",
        "tag": tag,
        "asset_version": asset_version,
        "source_url": release_source_url,
        "source_revision": tag,
        "build_recipe": RELEASE_RECIPE,
        "license": asset["license"],
        "license_class": asset["license_class"],
        "license_url": asset["license_url"],
        "assets": [
            {
                "id": ASSET_ID,
                "asset_id": ASSET_ID,
                "kind": "data",
                "asset_version": asset_version,
                "archive": archive_name,
                "format": "tar.gz",
                "sha256": sha,
                "size": size,
                "install_path": INSTALL_PATH,
                "bytes": asset["bytes"],
                "files": asset["files"],
                "license": asset["license"],
                "license_class": asset["license_class"],
                "license_url": asset["license_url"],
                "source_url": release_source_url,
                "source_revision": tag,
                "build_recipe": RELEASE_RECIPE,
                "manifest": per_asset_name,
                "sidecar": archive_name + ".sha256",
            }
        ],
    }
    write_manifest(release_dir / RELEASE_MANIFEST_NAME, combined)
    write_sha256sums(release_dir)
    return combined


def write_sha256sums(release_dir: Path) -> None:
    release_dir = Path(release_dir)
    names = []
    for p in sorted(release_dir.iterdir(), key=lambda x: x.name):
        if p.name == "SHA256SUMS" or not p.is_file() or p.is_symlink():
            continue
        names.append(p.name)
    lines = []
    for name in names:
        lines.append(f"{sha256_file(release_dir / name)}  {name}\n")
    out = release_dir / "SHA256SUMS"
    out.write_text("".join(lines), encoding="ascii")
    os.chmod(out, 0o644)


def verify_release(release_dir: Path, *, expected_version: Optional[str] = None,
                   rebuild_input: Optional[Path] = None) -> dict:
    release_dir = Path(release_dir)
    if release_dir.is_symlink() or not release_dir.is_dir():
        fail(f"release dir is not a real directory: {release_dir}")
    combined = _read_json(release_dir / RELEASE_MANIFEST_NAME, "voicepacks manifest")
    if combined.get("engine") != "espeak":
        fail("voicepacks manifest engine mismatch")
    tag = combined.get("tag")
    version = combined.get("asset_version")
    if expected_version is not None and version != expected_version:
        fail(f"voicepacks manifest asset_version {version!r} != {expected_version!r}")
    assets = combined.get("assets")
    if not isinstance(assets, list) or len(assets) != 1:
        fail("voicepacks manifest must contain exactly one asset")
    entry = assets[0]
    if entry.get("id") != ASSET_ID or entry.get("asset_id") != ASSET_ID:
        fail("voicepacks manifest asset id mismatch")
    archive_name = f"{ASSET_ID}-{version}.tar.gz"
    if entry.get("archive") != archive_name:
        fail("voicepacks manifest archive mismatch")
    archive_path = release_dir / archive_name
    if not archive_path.is_file() or archive_path.is_symlink():
        fail(f"release archive missing: {archive_path}")
    sha = sha256_file(archive_path)
    size = archive_path.stat().st_size
    if entry.get("sha256") != sha or entry.get("size") != size:
        fail("release archive digest/size mismatch")
    sidecar = release_dir / (archive_name + ".sha256")
    if not sidecar.is_file() or sidecar.is_symlink():
        fail("release archive sidecar missing")
    if sidecar.read_bytes() != f"{sha}  {archive_name}\n".encode("ascii"):
        fail("release archive sidecar mismatch")
    catalog_manifest = _read_json(release_dir / CATALOG_MANIFEST_NAME, "catalog manifest")
    cat_assets = catalog_manifest.get("assets")
    if not isinstance(cat_assets, list) or len(cat_assets) != 1:
        fail("catalog manifest must contain one asset")
    cat = cat_assets[0]
    if cat.get("sha256") != sha or cat.get("size") != size or cat.get("archive") != archive_name:
        fail("catalog manifest does not match release archive")
    per_asset_path = release_dir / str(entry.get("manifest", ""))
    per_asset = _read_json(per_asset_path, "per-asset manifest")
    if per_asset.get("archive") != archive_name or per_asset.get("sha256") != sha or per_asset.get("size") != size:
        fail("per-asset manifest does not match release archive")
    if per_asset.get("tag") != tag or per_asset.get("asset_version") != version:
        fail("per-asset manifest tag/version mismatch")
    # Validate archive layout by extracting in a project-local temp dir.
    with tempfile.TemporaryDirectory(prefix="voicepacks-verify-") as td:
        extract_dir = Path(td) / "payload"
        extract_input_archive(archive_path, extract_dir)
        payload = validate_espeak_data(extract_dir)
        if payload["files"] != cat.get("files") or payload["bytes"] != cat.get("bytes"):
            fail("release archive payload count/bytes do not match catalog manifest")
        if payload["files"] != per_asset.get("files") or payload["bytes"] != per_asset.get("bytes"):
            fail("release archive payload count/bytes do not match per-asset manifest")
    # SHA256SUMS exact union.
    sums_path = release_dir / "SHA256SUMS"
    if not sums_path.is_file() or sums_path.is_symlink():
        fail("SHA256SUMS missing")
    listed = {}
    for line in sums_path.read_text(encoding="ascii").splitlines():
        if not line:
            continue
        parts = line.split("  ", 1)
        if len(parts) != 2:
            fail(f"malformed SHA256SUMS line: {line!r}")
        if parts[1] in listed:
            fail(f"duplicate SHA256SUMS entry: {parts[1]!r}")
        listed[parts[1]] = parts[0]
    actual = {
        p.name for p in release_dir.iterdir()
        if p.is_file() and not p.is_symlink() and p.name != "SHA256SUMS"
    }
    if set(listed) != actual:
        fail(f"SHA256SUMS entry set mismatch: listed={sorted(listed)} actual={sorted(actual)}")
    for name, digest in listed.items():
        if sha256_file(release_dir / name) != digest:
            fail(f"SHA256SUMS digest mismatch: {name}")
    if rebuild_input is not None:
        with tempfile.TemporaryDirectory(prefix="voicepacks-rebuild-") as td:
            manifest = build_asset(
                input_path=Path(rebuild_input),
                out_dir=Path(td),
                manifest_out=None,
                asset_version=version,
                source_url=cat["source_url"],
                source_revision=cat["source_revision"],
                license_overrides={},
                dry_run=False,
            )
            rebuilt = Path(td) / archive_name
            if sha256_file(rebuilt) != sha:
                fail("rebuilt archive is not byte-identical to the release archive")
    return {
        "ok": True,
        "tag": tag,
        "asset_version": version,
        "archive": archive_name,
        "sha256": sha,
        "size": size,
        "files": cat["files"],
        "bytes": cat["bytes"],
        "source_input_sha256": catalog_manifest.get("source_input_sha256"),
    }


def scan(lock_path: Path, allowlist_path: Path, root: Path) -> dict:
    """Validate the pinned dormant source and allowlist; report changes."""
    lock = _read_json(lock_path, "upstream-data lock")
    allow = _read_json(allowlist_path, "voicepacks allowlist")
    if lock.get("engine") != "espeak" or allow.get("engine") != "espeak":
        fail("engine mismatch in lock/allowlist")
    assets = allow.get("assets")
    if not isinstance(assets, list) or not assets:
        fail("allowlist has no assets")
    allowed = {a.get("id"): a for a in assets if isinstance(a, dict)}
    source = lock.get("source")
    if not isinstance(source, dict):
        fail("lock has no source block")
    tree_rel = source.get("vendored_tree", "upstream/espeak")
    input_path = Path(root) / tree_rel
    if not input_path.is_dir():
        fail(f"vendored source tree missing: {input_path}")
    before = (lock_path.read_bytes(), allowlist_path.read_bytes())
    root_dir, temp_dir = resolve_input_root(input_path, _is_espeak_root)
    try:
        payload = validate_espeak_data(root_dir)
        source_digest = payload_digest({"espeak-data": payload["entries"]})
    finally:
        if temp_dir is not None:
            shutil.rmtree(temp_dir, ignore_errors=True)
    locked_digest = source.get("source_input_sha256")
    locked_version = lock.get("active_asset_version")
    locked_tag = lock.get("release_tag")
    locked_assets = lock.get("assets")
    result = {
        "engine": "espeak",
        "source_input_sha256": source_digest,
        "locked_source_input_sha256": locked_digest,
        "locked_asset_version": locked_version,
        "locked_tag": locked_tag,
        "assets": [],
        "changed": False,
    }
    if source_digest != locked_digest:
        result["changed"] = True
        result["reason"] = "source input digest differs from upstream-data.lock.json"
        return result
    if not isinstance(locked_assets, list) or not locked_assets:
        result["changed"] = True
        result["reason"] = "upstream-data.lock.json has no pinned assets"
        return result
    for locked in locked_assets:
        if not isinstance(locked, dict):
            fail("lock asset must be an object")
        aid = locked.get("id")
        if aid not in allowed:
            fail(f"lock asset {aid!r} is not allowlisted")
        a = allowed[aid]
        if a.get("asset_version") != locked_version:
            result["changed"] = True
            result["reason"] = "allowlist asset_version differs from lock"
            return result
        expected_archive = f"{aid}-{locked_version}.tar.gz"
        if locked.get("archive") != expected_archive or a.get("archive") != expected_archive:
            fail("lock/allowlist archive name mismatch")
        result["assets"].append({
            "id": aid,
            "archive": expected_archive,
            "sha256": locked.get("sha256"),
            "size": locked.get("size"),
            "files": payload["files"],
            "bytes": payload["bytes"],
        })
    if before != (lock_path.read_bytes(), allowlist_path.read_bytes()):
        result["changed"] = True
        result["reason"] = "lock/allowlist changed"
    if not result["changed"]:
        result["status"] = "no-changes"
    else:
        result.setdefault("status", "changes")
    return result


def _resolve_for_cli(path_arg: Optional[str], default: Path) -> Path:
    if path_arg:
        p = Path(path_arg)
        if not p.is_absolute():
            p = Path.cwd() / p
        return p
    return default


def parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="build espeak-data archive")
    b.add_argument("--input", default=str(REPO_ROOT / "upstream" / "espeak"))
    b.add_argument("--out-dir", default=str(REPO_ROOT / "build" / "data-assets" / "espeak"))
    b.add_argument("--manifest-out", default=None)
    b.add_argument("--asset-version", default=DEFAULT_ASSET_VERSION)
    b.add_argument("--source-url", default=DEFAULT_SOURCE_URL)
    b.add_argument("--source-revision", default=DEFAULT_SOURCE_REVISION)
    b.add_argument("--license-map", default=None)
    b.add_argument("--dry-run", action="store_true")

    r = sub.add_parser("package-release", help="write release sidecars/manifests")
    r.add_argument("--out-dir", default=str(REPO_ROOT / "build" / "data-assets" / "espeak"))
    r.add_argument("--release-dir", required=True)
    r.add_argument("--tag", default=DEFAULT_TAG)
    r.add_argument("--asset-version", default=DEFAULT_ASSET_VERSION)

    v = sub.add_parser("verify", help="verify a release directory")
    v.add_argument("--release-dir", required=True)
    v.add_argument("--asset-version", default=None)
    v.add_argument("--rebuild-input", default=None)

    s = sub.add_parser("scan", help="validate lock/allowlist against pinned source")
    s.add_argument("--lock", default=str(REPO_ROOT / "upstream-data.lock.json"))
    s.add_argument("--allowlist", default=str(REPO_ROOT / "configs" / "voicepacks-allowlist.json"))
    s.add_argument("--root", default=str(REPO_ROOT))
    return p


def main(argv: Optional[list[str]] = None) -> int:
    args = parser().parse_args(argv)
    try:
        if args.cmd == "build":
            overrides = load_license_map(Path(args.license_map) if args.license_map else None)
            manifest = build_asset(
                input_path=Path(args.input),
                out_dir=Path(args.out_dir),
                manifest_out=Path(args.manifest_out) if args.manifest_out else None,
                asset_version=args.asset_version,
                source_url=args.source_url,
                source_revision=args.source_revision,
                license_overrides=overrides,
                dry_run=args.dry_run,
            )
            if args.dry_run:
                print(json.dumps(manifest, indent=2, sort_keys=True))
            else:
                asset = manifest["assets"][0]
                print(f"{asset['archive']}  sha256={asset['sha256']}  size={asset['size']}")
                target = args.manifest_out or str(Path(args.out_dir) / CATALOG_MANIFEST_NAME)
                print(f"manifest: {target}")
            return 0
        if args.cmd == "package-release":
            doc = build_release(
                out_dir=Path(args.out_dir),
                release_dir=Path(args.release_dir),
                tag=args.tag,
                asset_version=args.asset_version,
            )
            print(json.dumps(doc, indent=2, sort_keys=True))
            return 0
        if args.cmd == "verify":
            res = verify_release(
                Path(args.release_dir),
                expected_version=args.asset_version,
                rebuild_input=Path(args.rebuild_input) if args.rebuild_input else None,
            )
            print(json.dumps(res, indent=2, sort_keys=True))
            return 0
        if args.cmd == "scan":
            res = scan(Path(args.lock), Path(args.allowlist), Path(args.root))
            print(json.dumps(res, indent=2, sort_keys=True))
            return 0
    except DataAssetError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
