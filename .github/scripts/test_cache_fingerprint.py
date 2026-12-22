"""Regression tests for compiler-cache content fingerprinting."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

import cache_fingerprint as cf

SCRIPT = Path(__file__).resolve().with_name("cache_fingerprint.py")
CCACHE = shutil.which("ccache")
CXX = shutil.which("g++")


class CacheFingerprintTest(unittest.TestCase):
    def make_fixture(self) -> Path:
        tmp = tempfile.TemporaryDirectory(prefix="crossdeck-cache-")
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        (root / "ab").mkdir()
        (root / "ab" / "object").write_bytes(b"\x5a" * (100 * 1024))
        (root / "ab" / "object.txt").write_text("warning text\n", encoding="utf-8")
        return root

    def run_cli(self, *args: str, output_file: Path) -> subprocess.CompletedProcess:
        env = {**os.environ, "GITHUB_OUTPUT": str(output_file)}
        return subprocess.run(
            [sys.executable, "-B", str(SCRIPT), *args],
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )

    @staticmethod
    def parse_outputs(output_file: Path) -> dict:
        return dict(
            line.split("=", 1)
            for line in output_file.read_text(encoding="utf-8").splitlines()
            if "=" in line
        )

    def test_first_run_writes_marker_and_second_run_skips_save(self):
        root = self.make_fixture()
        first = cf.check_fingerprint(root)
        self.assertTrue(first["changed"])
        self.assertEqual(first["previous"], "missing")
        self.assertRegex(first["fingerprint"], r"^[0-9a-f]{64}$")

        marker = root / cf.MARKER
        self.assertEqual(
            marker.read_bytes(), f"sha256:{first['fingerprint']}\n".encode("utf-8")
        )
        os.utime(marker, (1_000_000_000, 1_000_000_000))

        second = cf.check_fingerprint(root)
        self.assertFalse(second["changed"])
        self.assertEqual(second["previous"], "same")
        self.assertEqual(second["fingerprint"], first["fingerprint"])
        # Unchanged check must not rewrite the marker file.
        self.assertEqual(int(marker.stat().st_mtime), 1_000_000_000)

    def test_legacy_cache_without_marker_saves_once(self):
        root = self.make_fixture()
        self.assertTrue(cf.check_fingerprint(root)["changed"])
        (root / cf.MARKER).unlink()

        rerun = cf.check_fingerprint(root)
        self.assertTrue(rerun["changed"])
        self.assertEqual(rerun["previous"], "missing")

        settled = cf.check_fingerprint(root)
        self.assertFalse(settled["changed"])
        self.assertEqual(settled["previous"], "same")

    def test_same_size_mutation_and_new_object_invalidate_marker(self):
        root = self.make_fixture()
        cf.check_fingerprint(root)

        obj = root / "ab" / "object"
        mutated = bytearray(b"\x5a" * (100 * 1024))
        mutated[100] = 0x5B
        obj.write_bytes(bytes(mutated))

        after_mutation = cf.check_fingerprint(root)
        self.assertTrue(after_mutation["changed"])
        self.assertEqual(after_mutation["previous"], "different")
        self.assertFalse(cf.check_fingerprint(root)["changed"])

        (root / "cd").write_text("new cached object", encoding="utf-8")
        after_add = cf.check_fingerprint(root)
        self.assertTrue(after_add["changed"])
        self.assertEqual(after_add["previous"], "different")

    def test_mtime_changes_and_corrupted_marker_handling(self):
        root = self.make_fixture()
        initial = cf.content_fingerprint(root)

        # Arbitrary or non-UTF-8 marker content does not alter content digest.
        (root / cf.MARKER).write_bytes(b"\xff\xfearbitrary old marker")
        os.utime(root / "ab" / "object", (1_000_000_000, 1_000_000_000))
        self.assertEqual(cf.content_fingerprint(root), initial)

        first = cf.check_fingerprint(root)
        self.assertTrue(first["changed"])
        self.assertEqual(first["previous"], "different")

        second = cf.check_fingerprint(root)
        self.assertFalse(second["changed"])
        self.assertEqual(second["previous"], "same")

    def test_renaming_object_changes_identity(self):
        root = self.make_fixture()
        original = cf.content_fingerprint(root)
        (root / "ab" / "renamed").write_text("warning text\n", encoding="utf-8")
        (root / "ab" / "object.txt").unlink()
        self.assertNotEqual(cf.content_fingerprint(root), original)

    def test_modes_are_domain_separated(self):
        root = self.make_fixture()
        xmake_digest = cf.content_fingerprint(root, mode="xmake")
        gnu_digest = cf.content_fingerprint(root, mode="gnu-ccache")
        self.assertNotEqual(xmake_digest, gnu_digest)

        first = cf.check_fingerprint(root, mode="xmake")
        self.assertTrue(first["changed"])
        switched = cf.check_fingerprint(root, mode="gnu-ccache")
        self.assertTrue(switched["changed"])
        self.assertEqual(switched["previous"], "different")

    def test_symlinks_are_rejected_and_never_followed(self):
        root = self.make_fixture()
        link = root / "ab" / "link"
        try:
            os.symlink("object", link)
        except OSError:
            self.skipTest("symlink permission unavailable")
        with self.assertRaisesRegex(ValueError, "unsupported cache entry type"):
            cf.content_fingerprint(root)

        # Also reject symlinked marker and symlinked cache root (even with trailing slash).
        link.unlink()
        marker = root / cf.MARKER
        os.symlink("ab/object.txt", marker)
        with self.assertRaisesRegex(ValueError, "unsupported cache entry type"):
            cf.content_fingerprint(root)
        marker.unlink()

        root_link = root.parent / f"{root.name}-symlink"
        self.addCleanup(lambda: root_link.unlink() if root_link.is_symlink() else None)
        os.symlink(root, root_link)
        with self.assertRaisesRegex(ValueError, "unsupported cache root type"):
            cf.content_fingerprint(f"{root_link}{os.sep}")

        # Even an ignored name in gnu-ccache mode must not allow a symlink.
        lock_link = root / "lock"
        os.symlink(root / "ab", lock_link)
        with self.assertRaisesRegex(ValueError, "unsupported cache entry type"):
            cf.content_fingerprint(root, mode="gnu-ccache")

    def test_gnu_ccache_mode_ignores_volatile_metadata_and_tracks_objects(self):
        tmp = tempfile.TemporaryDirectory(prefix="crossdeck-gnu-ccache-")
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)

        (root / "4" / "4").mkdir(parents=True)
        (root / "4" / "4" / "manifestM").write_bytes(b"manifest-v1")
        (root / "4" / "4" / "stats").write_text("0 1 2\n", encoding="utf-8")
        (root / "4" / "stats").write_text("0 0 0\n", encoding="utf-8")
        (root / "ccache.conf").write_text("max_size = 500.0M\n", encoding="utf-8")
        (root / "lock").mkdir()
        (root / "lock" / "entry.lock").write_text("pid:1\n", encoding="utf-8")
        (root / "tmp").mkdir()
        (root / "tmp" / "scratch.tmp").write_text("temp\n", encoding="utf-8")

        first = cf.check_fingerprint(root, mode="gnu-ccache")
        self.assertTrue(first["changed"])
        self.assertEqual(first["previous"], "missing")

        # Mutate every volatile GNU ccache file/dir (including stale symlink in real lock/).
        (root / "4" / "4" / "stats").write_text("9 9 9999999\n", encoding="utf-8")
        (root / "4" / "stats").write_text("1 2 3\n", encoding="utf-8")
        (root / "ccache.conf").write_text("max_size = 1.0G\n", encoding="utf-8")
        (root / "lock" / "entry.lock").write_text("pid:2\n", encoding="utf-8")
        (root / "tmp" / "scratch2.tmp").write_text("temp2\n", encoding="utf-8")
        try:
            os.symlink("host:1234:1700000000", root / "lock" / "stale.lock")
        except OSError:
            pass

        second = cf.check_fingerprint(root, mode="gnu-ccache")
        self.assertFalse(second["changed"])
        self.assertEqual(second["previous"], "same")
        self.assertEqual(second["fingerprint"], first["fingerprint"])

        # Real cached object additions still invalidate the fingerprint.
        (root / "5" / "c").mkdir(parents=True)
        (root / "5" / "c" / "resultR").write_bytes(b"object-bytes")
        third = cf.check_fingerprint(root, mode="gnu-ccache")
        self.assertTrue(third["changed"])
        self.assertEqual(third["previous"], "different")
        self.assertNotEqual(third["fingerprint"], first["fingerprint"])

    def test_cli_writes_github_outputs_and_falls_back_safely_on_error(self):
        root = self.make_fixture()
        out1 = root.parent / f"{root.name}-out1.txt"
        out2 = root.parent / f"{root.name}-out2.txt"
        out3 = root.parent / f"{root.name}-out3.txt"
        for f in (out1, out2, out3):
            self.addCleanup(lambda p=f: p.unlink() if p.exists() else None)

        res1 = self.run_cli("--directory", str(root), output_file=out1)
        self.assertEqual(res1.returncode, 0, res1.stderr)
        kv1 = self.parse_outputs(out1)
        self.assertEqual(kv1["changed"], "true")
        self.assertEqual(kv1["previous"], "missing")
        self.assertRegex(kv1["fingerprint"], r"^[0-9a-f]{64}$")

        res2 = self.run_cli("--directory", str(root), output_file=out2)
        self.assertEqual(res2.returncode, 0, res2.stderr)
        kv2 = self.parse_outputs(out2)
        self.assertEqual(kv2["changed"], "false")
        self.assertEqual(kv2["previous"], "same")
        self.assertEqual(kv2["fingerprint"], kv1["fingerprint"])

        # Missing directory must fall back to changed=true without failing the build.
        missing = root.parent / f"{root.name}-missing"
        res3 = self.run_cli("--directory", str(missing), output_file=out3)
        self.assertEqual(res3.returncode, 0, res3.stderr)
        self.assertIn("Cache fingerprint skipped:", res3.stderr)
        kv3 = self.parse_outputs(out3)
        self.assertEqual(
            kv3,
            {
                "changed": "true",
                "fingerprint": "unavailable",
                "previous": "unavailable",
            },
        )

    @unittest.skipUnless(CCACHE and CXX, "ccache and g++ are required for real GNU ccache test")
    def test_real_gnu_ccache_hit_deduplicates_across_zero_stats(self):
        tmp = tempfile.TemporaryDirectory(prefix="crossdeck-real-ccache-")
        self.addCleanup(tmp.cleanup)
        work = Path(tmp.name)
        cache_dir = work / "ccache"
        cache_dir.mkdir()
        src = work / "sample.cpp"
        obj = work / "sample.o"
        src.write_text("int add(int a, int b) { return a + b; }\n", encoding="utf-8")
        env = {**os.environ, "CCACHE_DIR": str(cache_dir)}

        subprocess.check_call([CCACHE, "-M", "500M"], env=env, stdout=subprocess.DEVNULL)
        subprocess.check_call([CCACHE, "-z"], env=env, stdout=subprocess.DEVNULL)
        subprocess.check_call(
            [CCACHE, CXX, "-O2", "-c", str(src), "-o", str(obj)], env=env
        )

        first = cf.check_fingerprint(cache_dir, mode="gnu-ccache")
        self.assertTrue(first["changed"])
        self.assertEqual(first["previous"], "missing")

        # Advance past a 1-second boundary so `ccache -z` rewrites zero_timestamp
        # across every bucket stats file, then perform a 100% cache-hit compile.
        time.sleep(1.1)
        subprocess.check_call([CCACHE, "-z"], env=env, stdout=subprocess.DEVNULL)
        subprocess.check_call(
            [CCACHE, CXX, "-O2", "-c", str(src), "-o", str(obj)], env=env
        )

        second = cf.check_fingerprint(cache_dir, mode="gnu-ccache")
        self.assertFalse(second["changed"])
        self.assertEqual(second["previous"], "same")
        self.assertEqual(second["fingerprint"], first["fingerprint"])

        # Modify source so ccache stores a new compiled object.
        src.write_text("int add(int a, int b) { return a + b + 1; }\n", encoding="utf-8")
        subprocess.check_call(
            [CCACHE, CXX, "-O2", "-c", str(src), "-o", str(obj)], env=env
        )
        third = cf.check_fingerprint(cache_dir, mode="gnu-ccache")
        self.assertTrue(third["changed"])
        self.assertEqual(third["previous"], "different")
        self.assertNotEqual(third["fingerprint"], first["fingerprint"])


if __name__ == "__main__":
    unittest.main()
