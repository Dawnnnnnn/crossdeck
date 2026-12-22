"""Keep cache-save changes from reintroducing failed-run uploads or PR churn."""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github/workflows"


class CachePolicyTest(unittest.TestCase):
    def test_compiler_caches_need_successful_non_pr_default_branch_save(self):
        for filename in ("build.yml", "ci-p2p-tests.yml"):
            text = (WORKFLOWS / filename).read_text()
            saves = re.findall(
                r"name: (Save [^\n]*(?:ccache|object cache)[^\n]*)\n"
                r"        if: ([^\n]+)\n        uses: actions/cache/save@v5", text)
            self.assertGreaterEqual(len(saves), 4 if filename == "build.yml" else 1, filename)
            for name, condition in saves:
                self.assertIn("success()", condition, name)
                self.assertNotIn("always()", condition, name)
                self.assertIn("steps.cache-fingerprint.outputs.changed == 'true'", condition, name)
                self.assertTrue("github.event_name != 'pull_request'" in condition or "github.event.repository.default_branch" in condition, name)

    def test_main_build_ccache_is_only_written_from_default_branch(self):
        text = (WORKFLOWS / "build.yml").read_text()
        saves = re.findall(
            r"name: (Save [^\n]*(?:ccache|object cache)[^\n]*)\n        if: ([^\n]+)", text)
        self.assertEqual(len(saves), 4)
        for name, condition in saves:
            self.assertIn("github.event.repository.default_branch", condition, name)

    def test_fingerprint_checks_equal_save_guards(self):
        for filename in ("build.yml", "ci-p2p-tests.yml"):
            text = (WORKFLOWS / filename).read_text()
            checks = re.findall(r"name: Check [^\n]+ for content changes\n        id: cache-fingerprint\n        if: ([^\n]+)\n        shell: bash\n        run: node \.github/scripts/cache_fingerprint\.mjs ", text)
            self.assertGreaterEqual(len(checks), 4 if filename == "build.yml" else 1, filename)
            for condition in checks:
                self.assertNotIn("always()", condition)
                self.assertIn("success()", condition)
                self.assertTrue("github.event_name != 'pull_request'" in condition or "github.event.repository.default_branch" in condition)
            self.assertEqual(len(checks), text.count("id: cache-fingerprint"), filename)

    def test_package_saves_do_not_seed_on_failed_preparation(self):
        text = (WORKFLOWS / "build.yml").read_text()
        for name in ("Save Xmake delta packages cache", "Save Xmake packages cache"):
            matches = re.findall(r"name: " + re.escape(name) + r"\n        if: ([^\n]+)", text)
            self.assertEqual(len(matches), 2 if name == "Save Xmake packages cache" else 1)
            for condition in matches:
                self.assertIn("success()", condition)
                self.assertNotIn("always()", condition)

    def test_explicit_pr_writes_are_guarded(self):
        for filename in ("build-android.yml", "build-harmony.yml", "build-ios.yml", "ci-p2p-tests.yml"):
            text = (WORKFLOWS / filename).read_text()
            for save in re.finditer(r"uses: actions/cache/save@v\d+", text):
                before = text[:save.start()].rsplit("- name:", 1)[-1]
                self.assertIn("github.event_name != 'pull_request'", before, filename)
            self.assertNotIn("uses: actions/cache@v", text, filename)
            self.assertNotIn("cache: pip", text, filename)

    def test_automatic_toolchain_caches_off_for_prs(self):
        for filename in ("build-android.yml", "build-harmony.yml", "build-ios.yml", "../actions/ensure-xmake/action.yml"):
            text = (WORKFLOWS / filename).read_text()
            for name in ("actions-cache-folder", "actions-cache-key"):
                matches = re.findall(r"^\s+" + name + r": ([^\n]+)", text, re.M)
                self.assertEqual(len(matches), 1, (filename, name))
                self.assertIn("github.event_name != 'pull_request'", matches[0])

    def test_compiler_cache_fingerprint_follows_upstream_lru_pruning(self):
        text = (WORKFLOWS / "build.yml").read_text()
        for platform in ("Linux", "Windows", "macOS", "Android"):
            match = re.search(r"- name: Prune " + re.escape(platform) + r" [^\n]+Xmake build\.ccache[^\n]+\n[\s\S]+?\n\n(?=      - name: (Check|Save))", text)
            self.assertIsNotNone(match, platform)
            self.assertEqual(match.group(1), "Check", platform)
            prune = re.search(r"- name: Prune " + re.escape(platform) + r" [^\n]+\n[\s\S]+?\n\n", text)
            self.assertIn("if: always()", prune.group(0), platform)  # keep pruning even after a failed compile


if __name__ == "__main__":
    unittest.main()
