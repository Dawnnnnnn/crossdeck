#!/usr/bin/env python3
"""Prune superseded, duplicate, tag-scoped, and closed-PR GitHub Actions caches.

Designed to run both before builds start (--phase pre) and after builds finish
(--phase post) so total repository cache usage stays well below the 10 GiB quota
without ever deleting the newest active cache of any needed prefix.
"""

import argparse
import json
import os
import re
import subprocess
import sys
from typing import Any, Dict, List, Optional, Set, Tuple

# Legacy prefixes that are unconditionally superseded.
ALWAYS_DELETE_PREFIXES: Tuple[str, ...] = (
    "linux-amd64-xmake-pkg-v1-",
    "linux-arm64-xmake-pkg-v1-",
)

# Pairs of (successor_prefix, superseded_prefix): delete the old prefix only
# once at least one non-tag, non-PR cache exists for the successor prefix.
CONDITIONAL_SUPERSEDED_PAIRS: Tuple[Tuple[str, str], ...] = (
    ("linux-amd64-xmake-pkg-v3-", "linux-amd64-xmake-pkg-v2-"),
    ("linux-arm64-xmake-pkg-v3-", "linux-arm64-xmake-pkg-v2-"),
    ("macos-x64-min13-xmake-pkg-v2-", "macos-x64-min13-xmake-pkg-v1-"),
)

# Keep strictly the single newest non-tag, non-PR cache per prefix.
SINGLE_GEN_PREFIXES: Tuple[str, ...] = (
    "linux-amd64-ccache-v1-",
    "linux-arm64-ccache-v1-",
    "linux-amd64-xmake-pkg-v3-",
    "linux-arm64-xmake-pkg-v3-",
    "linux-amd64-xmake-pkg-v2-",
    "linux-arm64-xmake-pkg-v2-",
    "win-x64-ccache-v1-",
    "win-x86-ccache-v1-",
    "win-x64-xmake-pkg-v1-",
    "win-x86-xmake-pkg-v1-",
    "win-x64-amf-v1-",
    "win-x64-cuda-headers-v1-",
    "macos-arm64-ccache-v1-",
    "macos-x64-ccache-v1-",
    "macos-arm64-min13-xmake-pkg-v1-",
    "macos-x64-min13-xmake-pkg-v2-",
    "android-arm64-ccache-v1-",
    "android-arm64-native-v1-",
    "android-gradle-v1-",
    "ubuntu24-android-sdk-v1-",
    "ubuntu24-p2p-ccache-v1-",
    "ubuntu24-libnice-0.1.24-abi5-v1-",
    "xmake-cache-crossdesk-toolchain-v1-Linux-X64-",
    "xmake-cache-crossdesk-toolchain-v1-Linux-ARM64-",
    "xmake-cache-crossdesk-toolchain-v1-Windows-X64-",
    "xmake-cache-crossdesk-toolchain-v1-macOS-X64-",
    "xmake-cache-crossdesk-toolchain-v1-macOS-ARM64-",
    "xmake-cache-ubuntu24-android-xmake",
)

PULL_REF_RE = re.compile(r"^refs/pull/(\d+)/")


def _normalize_cache(item: Dict[str, Any]) -> Dict[str, Any]:
    return {
        "id": item["id"],
        "key": item.get("key") or "",
        "ref": item.get("ref") or "",
        "created_at": item.get("created_at") or item.get("createdAt") or "",
        "size_in_bytes": int(item.get("size_in_bytes", item.get("sizeInBytes", 0)) or 0),
    }


def _decode_json_stream(raw: str) -> List[Any]:
    """Decode one or more concatenated JSON values produced by `gh api --paginate`."""
    decoder = json.JSONDecoder()
    items: List[Any] = []
    idx = 0
    length = len(raw)
    while idx < length:
        while idx < length and raw[idx].isspace():
            idx += 1
        if idx >= length:
            break
        obj, end = decoder.raw_decode(raw, idx)
        items.append(obj)
        idx = end
    return items


def list_caches(repo: str) -> List[Dict[str, Any]]:
    raw = subprocess.check_output(
        [
            "gh",
            "api",
            "--paginate",
            f"repos/{repo}/actions/caches?per_page=100",
        ],
        text=True,
    )
    pages = _decode_json_stream(raw)
    caches: List[Dict[str, Any]] = []
    for page in pages:
        if isinstance(page, dict):
            for item in page.get("actions_caches") or []:
                caches.append(_normalize_cache(item))
    return caches


def list_open_pr_numbers(repo: str) -> Optional[Set[int]]:
    try:
        raw = subprocess.check_output(
            [
                "gh",
                "api",
                "--paginate",
                f"repos/{repo}/pulls?state=open&per_page=100",
            ],
            text=True,
        )
        pages = _decode_json_stream(raw)
        open_prs: Set[int] = set()
        for page in pages:
            if isinstance(page, list):
                for pr in page:
                    if isinstance(pr, dict) and "number" in pr:
                        open_prs.add(int(pr["number"]))
            elif isinstance(page, dict) and "number" in page:
                open_prs.add(int(page["number"]))
        return open_prs
    except Exception as exc:
        print(f"Warning: could not query open PRs ({exc}); skipping PR cache cleanup.", flush=True)
        return None


def _is_tag_ref(ref: str) -> bool:
    return "/tags/" in ref


def _pull_number(ref: str) -> Optional[int]:
    match = PULL_REF_RE.match(ref)
    if match:
        return int(match.group(1))
    return None


def _is_branch_cache(cache: Dict[str, Any]) -> bool:
    ref = cache["ref"]
    return not _is_tag_ref(ref) and _pull_number(ref) is None


def select_caches_to_delete(
    caches: List[Dict[str, Any]],
    phase: str,
    current_ref: str = "",
    open_prs: Optional[Set[int]] = None,
) -> List[Tuple[Dict[str, Any], str]]:
    """Return ordered list of (cache, reason) pairs to delete."""
    reasons_by_id: Dict[int, Tuple[Dict[str, Any], str]] = {}

    def mark(cache: Dict[str, Any], reason: str) -> None:
        cid = int(cache["id"])
        if cid not in reasons_by_id:
            reasons_by_id[cid] = (cache, reason)

    branch_caches = [c for c in caches if _is_branch_cache(c)]

    # 1) Tag-scoped caches, closed-PR caches, and unconditionally superseded legacy caches.
    for c in caches:
        ref = c["ref"]
        key = c["key"]
        if _is_tag_ref(ref):
            if phase == "pre" and current_ref and ref == current_ref:
                continue
            mark(c, "tag-scoped")
            continue

        pr_num = _pull_number(ref)
        if pr_num is not None:
            if open_prs is not None and pr_num not in open_prs:
                mark(c, f"closed-pr-{pr_num}")
            continue

        if key.startswith(ALWAYS_DELETE_PREFIXES):
            mark(c, "legacy-superseded")

    # 2) Conditionally superseded prefixes (only deleted once successor exists on branch).
    for successor_prefix, old_prefix in CONDITIONAL_SUPERSEDED_PAIRS:
        has_successor = any(c["key"].startswith(successor_prefix) for c in branch_caches)
        if has_successor:
            for c in branch_caches:
                if c["key"].startswith(old_prefix):
                    mark(c, f"superseded-by-{successor_prefix}")

    # 3) Keep strictly the single newest branch cache per active prefix.
    for prefix in SINGLE_GEN_PREFIXES:
        matched = sorted(
            [c for c in branch_caches if c["key"].startswith(prefix)],
            key=lambda x: (x["created_at"], int(x["id"])),
            reverse=True,
        )
        for stale in matched[1:]:
            mark(stale, f"duplicate-{prefix}")

    return list(reasons_by_id.values())


def delete_cache(repo: str, cache_id: int) -> bool:
    proc = subprocess.run(
        ["gh", "api", "-X", "DELETE", f"repos/{repo}/actions/caches/{cache_id}"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    return proc.returncode == 0


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--phase",
        choices=("pre", "post"),
        default="post",
        help="Execution phase: pre (before builds) or post (after builds).",
    )
    parser.add_argument(
        "--repo",
        default=os.environ.get("GITHUB_REPOSITORY", ""),
        help="Target owner/repo (defaults to GITHUB_REPOSITORY).",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print what would be pruned without deleting caches.",
    )
    args = parser.parse_args(argv)

    if not args.repo:
        print("Error: --repo or GITHUB_REPOSITORY is required.", file=sys.stderr)
        return 1

    caches = list_caches(args.repo)
    total_before = sum(c["size_in_bytes"] for c in caches)
    has_pr_caches = any(_pull_number(c["ref"]) is not None for c in caches)
    open_prs = list_open_pr_numbers(args.repo) if has_pr_caches else None
    current_ref = os.environ.get("GITHUB_REF", "")

    to_delete = select_caches_to_delete(
        caches=caches,
        phase=args.phase,
        current_ref=current_ref,
        open_prs=open_prs,
    )

    deleted_ids: Set[int] = set()
    freed = 0
    for cache, reason in to_delete:
        cid = int(cache["id"])
        size_mb = cache["size_in_bytes"] / 1048576.0
        if args.dry_run:
            print(f"[dry-run] delete id={cid} ({size_mb:.1f} MiB, {reason}): {cache['key']}")
            deleted_ids.add(cid)
            freed += cache["size_in_bytes"]
            continue
        ok = delete_cache(args.repo, cid)
        status = "deleted" if ok else "skip/gone"
        print(f"[{status}] id={cid} ({size_mb:.1f} MiB, {reason}): {cache['key']}")
        if ok:
            deleted_ids.add(cid)
            freed += cache["size_in_bytes"]

    remaining = total_before - freed
    print(
        f"[{args.phase}-prune] caches={len(caches)} -> {len(caches) - len(deleted_ids)}, "
        f"pruned={len(deleted_ids)} ({freed / 1073741824.0:.2f} GiB), "
        f"total={total_before / 1073741824.0:.2f} GiB -> ~{remaining / 1073741824.0:.2f} GiB"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
