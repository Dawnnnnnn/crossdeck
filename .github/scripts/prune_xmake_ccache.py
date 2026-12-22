#!/usr/bin/env python3
"""Safely enforce an LRU size cap on Xmake's built-in build.ccache directory.

Xmake's local build cache (xmake/modules/private/cache/build_cache.lua) stores
each cached compilation unit inside a 2-hex-digit subdirectory as:
    <ccachedir>/<h0h1>/<cachekey>          (raw object file)
    <ccachedir>/<h0h1>/<cachekey>.txt      (optional compiler stdout/stderr)

Because Xmake does not update the cached object's mtime on cache hits (it only
copies it into build/.objs and touches the destination), pure mtime pruning
could evict older but still-used objects (e.g. minirtc) in favor of multiple
stale generations of frequently-edited modules (e.g. gui).

To preserve >90% hit rates while preventing unbounded multi-GB growth, this
script:
  1. Fingerprints object files produced by the current build (--active-objs-dir)
     using (file_size, 12 KiB sampled blake2b).
  2. Groups <cachekey> and <cachekey>.txt into indivisible entry pairs inside
     2-hex-digit subdirectories (leaving any other top-level files untouched).
  3. Marks entries matching active build objects as active and refreshes their
     mtime, ensuring active objects are always retained first.
  4. Retains remaining entries by descending mtime up to --max-mb, removing
     stale entry pairs atomically along with orphan .txt files and empty dirs.
"""

import argparse
import hashlib
import os
import sys
import time
from typing import Dict, List, Optional, Set, Tuple

HEX_CHARS = frozenset("0123456789abcdefABCDEF")
SAMPLE_CHUNK = 4096
OBJ_EXTENSIONS = (".o", ".obj")


def is_two_hex_dir(name: str) -> bool:
    return len(name) == 2 and name[0] in HEX_CHARS and name[1] in HEX_CHARS


def sample_fingerprint(path: str, size: int) -> Optional[Tuple[int, bytes]]:
    """Compute a fast deterministic (size, blake2b-16) fingerprint using <=12 KiB reads."""
    try:
        hasher = hashlib.blake2b(digest_size=16)
        with open(path, "rb") as fh:
            if size <= SAMPLE_CHUNK * 3:
                hasher.update(fh.read())
            else:
                hasher.update(fh.read(SAMPLE_CHUNK))
                fh.seek((size - SAMPLE_CHUNK) // 2)
                hasher.update(fh.read(SAMPLE_CHUNK))
                fh.seek(size - SAMPLE_CHUNK)
                hasher.update(fh.read(SAMPLE_CHUNK))
        return (size, hasher.digest())
    except OSError:
        return None


def collect_active_fingerprints(
    objs_dirs: List[str],
) -> Tuple[Set[int], Set[Tuple[int, bytes]]]:
    sizes: Set[int] = set()
    fingerprints: Set[Tuple[int, bytes]] = set()
    for root_dir in objs_dirs:
        if not root_dir or not os.path.isdir(root_dir):
            continue
        for dirpath, _, filenames in os.walk(root_dir):
            for fname in filenames:
                if not fname.lower().endswith(OBJ_EXTENSIONS):
                    continue
                fpath = os.path.join(dirpath, fname)
                try:
                    st = os.stat(fpath)
                except OSError:
                    continue
                if st.st_size <= 0:
                    continue
                fp = sample_fingerprint(fpath, st.st_size)
                if fp is not None:
                    sizes.add(st.st_size)
                    fingerprints.add(fp)
    return sizes, fingerprints


class CacheEntry:
    __slots__ = ("obj_path", "info_path", "obj_size", "total_size", "mtime", "active")

    def __init__(
        self,
        obj_path: str,
        info_path: Optional[str],
        obj_size: int,
        total_size: int,
        mtime: float,
        active: bool,
    ) -> None:
        self.obj_path = obj_path
        self.info_path = info_path
        self.obj_size = obj_size
        self.total_size = total_size
        self.mtime = mtime
        self.active = active


def prune_ccache(
    cache_dir: str,
    max_mb: int,
    active_objs_dirs: List[str],
    active_ceiling_ratio: float = 1.5,
) -> Dict[str, float]:
    t0 = time.monotonic()
    if not os.path.isdir(cache_dir):
        print(f"Xmake ccache dir does not exist ({cache_dir}); nothing to prune.")
        return {"before_bytes": 0, "after_bytes": 0, "pruned_entries": 0}

    active_sizes, active_fps = collect_active_fingerprints(active_objs_dirs)
    now = time.time()

    entries: List[CacheEntry] = []
    orphan_txts: List[Tuple[str, int]] = []
    before_bytes = 0
    before_files = 0
    hex_subdirs: List[str] = []

    try:
        top_iter = list(os.scandir(cache_dir))
    except OSError as exc:
        print(f"Warning: unable to scan {cache_dir}: {exc}", flush=True)
        return {"before_bytes": 0, "after_bytes": 0, "pruned_entries": 0}

    for sub in top_iter:
        if not sub.is_dir(follow_symlinks=False) or not is_two_hex_dir(sub.name):
            continue
        hex_subdirs.append(sub.path)
        grouped: Dict[str, Dict[str, Tuple[str, int, float]]] = {}
        try:
            with os.scandir(sub.path) as it:
                for de in it:
                    if not de.is_file(follow_symlinks=False):
                        continue
                    try:
                        st = de.stat(follow_symlinks=False)
                    except OSError:
                        continue
                    before_bytes += st.st_size
                    before_files += 1
                    name = de.name
                    if name.endswith(".txt"):
                        stem = name[:-4]
                        grouped.setdefault(stem, {})["txt"] = (de.path, st.st_size, st.st_mtime)
                    else:
                        grouped.setdefault(name, {})["obj"] = (de.path, st.st_size, st.st_mtime)
        except OSError:
            continue

        for _, pair in grouped.items():
            obj_rec = pair.get("obj")
            txt_rec = pair.get("txt")
            if obj_rec is None:
                if txt_rec is not None:
                    orphan_txts.append((txt_rec[0], txt_rec[1]))
                continue

            obj_path, obj_size, obj_mtime = obj_rec
            info_path = txt_rec[0] if txt_rec is not None else None
            total_size = obj_size + (txt_rec[1] if txt_rec is not None else 0)
            mtime = max(obj_mtime, txt_rec[2]) if txt_rec is not None else obj_mtime

            is_active = False
            if obj_size in active_sizes:
                fp = sample_fingerprint(obj_path, obj_size)
                if fp is not None and fp in active_fps:
                    is_active = True
                    mtime = now
                    try:
                        os.utime(obj_path, (now, now))
                        if info_path is not None:
                            os.utime(info_path, (now, now))
                    except OSError:
                        pass

            entries.append(
                CacheEntry(
                    obj_path=obj_path,
                    info_path=info_path,
                    obj_size=obj_size,
                    total_size=total_size,
                    mtime=mtime,
                    active=is_active,
                )
            )

    # Remove orphan .txt files whose companion object file no longer exists.
    removed_files = 0
    removed_bytes = 0
    for txt_path, txt_size in orphan_txts:
        try:
            os.unlink(txt_path)
            removed_files += 1
            removed_bytes += txt_size
        except OSError:
            pass

    soft_limit = max(1, max_mb) * 1024 * 1024
    active_ceiling = int(soft_limit * max(1.0, active_ceiling_ratio))

    # Active entries from the current build come first, followed by newest mtime.
    entries.sort(key=lambda e: (1 if e.active else 0, e.mtime), reverse=True)

    kept_bytes = 0
    kept_entries = 0
    kept_files = 0
    active_kept = 0
    active_kept_bytes = 0
    pruned_entries = 0

    for entry in entries:
        limit = active_ceiling if entry.active else soft_limit
        if kept_bytes + entry.total_size <= limit:
            kept_bytes += entry.total_size
            kept_entries += 1
            kept_files += 2 if entry.info_path is not None else 1
            if entry.active:
                active_kept += 1
                active_kept_bytes += entry.total_size
            continue

        pruned_entries += 1
        for fpath in (entry.obj_path, entry.info_path):
            if fpath is None:
                continue
            try:
                os.unlink(fpath)
                removed_files += 1
            except OSError:
                pass
        removed_bytes += entry.total_size

    # Clean up any 2-hex subdirectories that are now empty.
    for sub_path in hex_subdirs:
        try:
            os.rmdir(sub_path)
        except OSError:
            pass

    elapsed = time.monotonic() - t0
    print(
        f"Xmake build.ccache prune ({cache_dir}, cap={max_mb} MiB): "
        f"entries {len(entries)} -> {kept_entries} "
        f"(active={active_kept}/{active_kept_bytes / 1048576.0:.1f} MiB, "
        f"pruned={pruned_entries}, orphan_txt={len(orphan_txts)}), "
        f"files {before_files} -> {kept_files}, "
        f"size {before_bytes / 1048576.0:.1f} MiB -> {kept_bytes / 1048576.0:.1f} MiB "
        f"in {elapsed:.2f}s"
    )
    return {
        "before_bytes": before_bytes,
        "after_bytes": kept_bytes,
        "before_entries": len(entries),
        "kept_entries": kept_entries,
        "active_kept": active_kept,
        "pruned_entries": pruned_entries,
        "orphan_txts": len(orphan_txts),
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache-dir", required=True, help="Path to Xmake build.ccache directory.")
    parser.add_argument(
        "--max-mb",
        type=int,
        required=True,
        help="Target uncompressed size cap in MiB.",
    )
    parser.add_argument(
        "--active-objs-dir",
        action="append",
        default=[],
        help="Optional build/.objs directory whose objects should be prioritized and touched.",
    )
    args = parser.parse_args(argv)
    prune_ccache(
        cache_dir=args.cache_dir,
        max_mb=args.max_mb,
        active_objs_dirs=args.active_objs_dir,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
