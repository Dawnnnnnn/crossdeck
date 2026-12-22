#!/usr/bin/env python3
"""Content identity for compiler-cache directories.

Run after a build (and after optional LRU pruning) and before
actions/cache/save so unchanged caches skip redundant uploads. The marker file
lives at the cache root and is excluded from the content digest.
"""

import argparse
import hashlib
import os
import stat
import sys
from typing import Dict, FrozenSet, List, Optional, Tuple, Union

MARKER = ".crossdesk-cache-fingerprint-v1"
DOMAIN = b"crossdesk-cache-fingerprint-v1\0"
MODES = ("xmake", "gnu-ccache")
READ_CHUNK_BYTES = 1024 * 1024

MODE_IGNORED_FILES: Dict[str, FrozenSet[str]] = {
    "xmake": frozenset(),
    "gnu-ccache": frozenset({"stats", "ccache.conf"}),
}

MODE_IGNORED_DIRS: Dict[str, FrozenSet[str]] = {
    "xmake": frozenset(),
    "gnu-ccache": frozenset({"lock", "tmp"}),
}

PathLike = Union[str, os.PathLike]


def _is_junction(path: str) -> bool:
    isjunction = getattr(os.path, "isjunction", None)
    return bool(isjunction(path)) if isjunction is not None else False


def _is_symlink_or_junction(entry: "os.DirEntry[str]") -> bool:
    return entry.is_symlink() or _is_junction(entry.path)


def _walk(
    current_dir: str,
    rel_prefix: str,
    files: List[Tuple[str, str, int]],
    ignored_files: FrozenSet[str],
    ignored_dirs: FrozenSet[str],
) -> None:
    with os.scandir(current_dir) as entries:
        for entry in entries:
            relative = f"{rel_prefix}/{entry.name}" if rel_prefix else entry.name
            if _is_symlink_or_junction(entry):
                # Reject symlinks/junctions rather than silently following or
                # ignoring them, so two different caches cannot hash equal.
                raise ValueError(f"unsupported cache entry type: {relative}")

            if relative == MARKER:
                if not entry.is_file(follow_symlinks=False):
                    raise ValueError(f"unsupported cache entry type: {relative}")
                continue

            if entry.is_dir(follow_symlinks=False):
                if entry.name in ignored_dirs:
                    continue
                _walk(entry.path, relative, files, ignored_files, ignored_dirs)
            elif entry.is_file(follow_symlinks=False):
                if entry.name in ignored_files:
                    continue
                st = entry.stat(follow_symlinks=False)
                if not stat.S_ISREG(st.st_mode):
                    raise ValueError(f"unsupported cache entry type: {relative}")
                files.append((relative, entry.path, st.st_size))
            else:
                raise ValueError(f"unsupported cache entry type: {relative}")


def _validate_root(root: PathLike) -> str:
    root_path = os.path.normpath(os.fspath(root))
    if _is_junction(root_path):
        raise ValueError(f"unsupported cache root type: {root_path}")
    st = os.lstat(root_path)
    if stat.S_ISLNK(st.st_mode) or not stat.S_ISDIR(st.st_mode):
        raise ValueError(f"unsupported cache root type: {root_path}")
    return root_path


def content_fingerprint(root: PathLike, mode: str = "xmake") -> str:
    """Hash sorted relative paths and file bytes, ignoring metadata like mtime."""
    if mode not in MODES:
        raise ValueError(f"unsupported fingerprint mode: {mode}")

    root_path = _validate_root(root)
    files: List[Tuple[str, str, int]] = []
    _walk(
        root_path,
        "",
        files,
        MODE_IGNORED_FILES[mode],
        MODE_IGNORED_DIRS[mode],
    )
    files.sort(key=lambda item: item[0])

    hasher = hashlib.sha256()
    hasher.update(DOMAIN)
    hasher.update(b"mode\0" + mode.encode("utf-8") + b"\0")

    open_flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
    buf = bytearray(READ_CHUNK_BYTES)
    mv = memoryview(buf)

    for relative, full_path, size in files:
        name_bytes = relative.encode("utf-8")
        hasher.update(
            b"file\0"
            + str(len(name_bytes)).encode("ascii")
            + b"\0"
            + name_bytes
            + b"\0"
            + str(size).encode("ascii")
            + b"\0"
        )
        fd = os.open(full_path, open_flags)
        try:
            fst = os.fstat(fd)
            if not stat.S_ISREG(fst.st_mode):
                raise ValueError(f"unsupported cache entry type: {relative}")
            if fst.st_size != size:
                raise ValueError(f"cache file changed size while hashing: {relative}")
            remaining = size
            with os.fdopen(fd, "rb", buffering=0) as fh:
                fd = -1
                while remaining > 0:
                    view = mv[: min(READ_CHUNK_BYTES, remaining)]
                    count = fh.readinto(view)
                    if not count:
                        raise ValueError(
                            f"cache file changed size while hashing: {relative}"
                        )
                    hasher.update(view[:count])
                    remaining -= count
                if fh.read(1):
                    raise ValueError(
                        f"cache file changed size while hashing: {relative}"
                    )
        finally:
            if fd >= 0:
                os.close(fd)

    return hasher.hexdigest()


def _read_marker_bytes(marker_path: str) -> Optional[bytes]:
    open_flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(marker_path, open_flags)
    except FileNotFoundError:
        return None
    try:
        fst = os.fstat(fd)
        if not stat.S_ISREG(fst.st_mode):
            raise ValueError(f"unsupported cache entry type: {MARKER}")
        with os.fdopen(fd, "rb") as fh:
            fd = -1
            return fh.read()
    finally:
        if fd >= 0:
            os.close(fd)


def _write_marker_bytes(marker_path: str, payload: bytes) -> None:
    open_flags = (
        os.O_WRONLY
        | os.O_CREAT
        | os.O_TRUNC
        | getattr(os, "O_BINARY", 0)
        | getattr(os, "O_NOFOLLOW", 0)
    )
    fd = os.open(marker_path, open_flags, 0o644)
    try:
        fst = os.fstat(fd)
        if not stat.S_ISREG(fst.st_mode):
            raise ValueError(f"unsupported cache entry type: {MARKER}")
        with os.fdopen(fd, "wb") as fh:
            fd = -1
            fh.write(payload)
    finally:
        if fd >= 0:
            os.close(fd)


def check_fingerprint(root: PathLike, mode: str = "xmake") -> Dict[str, object]:
    """Compare directory fingerprint against its marker and update on change.

    A missing marker (legacy cache) always causes one save to establish
    deduplication metadata.
    """
    digest = content_fingerprint(root, mode=mode)
    root_path = _validate_root(root)
    marker_path = os.path.join(root_path, MARKER)
    expected = f"sha256:{digest}\n".encode("utf-8")

    previous_bytes = _read_marker_bytes(marker_path)
    if previous_bytes is None:
        previous = "missing"
        changed = True
    elif previous_bytes == expected:
        previous = "same"
        changed = False
    else:
        previous = "different"
        changed = True

    if changed:
        _write_marker_bytes(marker_path, expected)

    return {
        "changed": changed,
        "fingerprint": digest,
        "previous": previous,
    }


def _write_github_output(output_path: str, result: Dict[str, object]) -> None:
    changed_text = "true" if result["changed"] else "false"
    with open(output_path, "a", encoding="utf-8", newline="\n") as fh:
        fh.write(f"changed={changed_text}\n")
        fh.write(f"fingerprint={result['fingerprint']}\n")
        fh.write(f"previous={result['previous']}\n")


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--directory",
        required=True,
        help="Path to the compiler cache directory to fingerprint.",
    )
    parser.add_argument(
        "--mode",
        choices=MODES,
        default="xmake",
        help="Cache layout mode: xmake (default) or gnu-ccache.",
    )
    args = parser.parse_args(argv)

    try:
        result = check_fingerprint(args.directory, mode=args.mode)
    except (OSError, ValueError) as exc:
        # Cache maintenance must never turn a successful build into a failed
        # job. Without a valid comparison, retain the fallback and save.
        reason = " ".join(str(exc).splitlines())
        print(f"Cache fingerprint skipped: {reason}", file=sys.stderr)
        result = {
            "changed": True,
            "fingerprint": "unavailable",
            "previous": "unavailable",
        }

    status = "changed" if result["changed"] else "unchanged"
    print(
        f"Cache content {status} (mode={args.mode}, previous={result['previous']}); "
        f"fingerprint sha256:{result['fingerprint']}"
    )

    output_path = os.environ.get("GITHUB_OUTPUT")
    if output_path:
        _write_github_output(output_path, result)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
