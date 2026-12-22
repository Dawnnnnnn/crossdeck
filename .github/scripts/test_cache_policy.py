"""Keep cache-save changes from reintroducing failed-run uploads, PR churn, or ordering bugs."""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github/workflows"
SCRIPTS = ROOT / ".github/scripts"


def _step_blocks(text: str):
    """Split workflow text into (step_name, block_text) tuples in file order."""
    matches = list(re.finditer(r"(?m)^      - name: ([^\n]+)\n", text))
    blocks = []
    for idx, match in enumerate(matches):
        start = match.start()
        end = matches[idx + 1].start() if idx + 1 < len(matches) else len(text)
        blocks.append((match.group(1).strip(), text[start:end]))
    return blocks


class CachePolicyTest(unittest.TestCase):
    def test_compiler_caches_need_successful_non_pr_default_branch_save(self):
        for filename in ("build.yml", "ci-p2p-tests.yml"):
            text = (WORKFLOWS / filename).read_text(encoding="utf-8")
            saves = re.findall(
                r"name: (Save [^\n]*(?:ccache|object cache)[^\n]*)\n"
                r"        if: ([^\n]+)\n        uses: actions/cache/save@v5",
                text,
            )
            self.assertGreaterEqual(
                len(saves), 4 if filename == "build.yml" else 1, filename
            )
            for name, condition in saves:
                self.assertIn("success()", condition, name)
                self.assertNotIn("always()", condition, name)
                self.assertIn(
                    "steps.cache-fingerprint.outputs.changed == 'true'", condition, name
                )
                self.assertTrue(
                    "github.event_name != 'pull_request'" in condition
                    or "github.event.repository.default_branch" in condition,
                    name,
                )

    def test_main_build_ccache_is_only_written_from_default_branch(self):
        text = (WORKFLOWS / "build.yml").read_text(encoding="utf-8")
        saves = re.findall(
            r"name: (Save [^\n]*(?:ccache|object cache)[^\n]*)\n        if: ([^\n]+)",
            text,
        )
        self.assertEqual(len(saves), 4)
        for name, condition in saves:
            self.assertIn("github.event.repository.default_branch", condition, name)

    def test_fingerprint_checks_use_python_script_and_match_save_guards(self):
        self.assertTrue((SCRIPTS / "cache_fingerprint.py").is_file())
        self.assertFalse((SCRIPTS / "cache_fingerprint.mjs").exists())

        for filename in ("build.yml", "ci-p2p-tests.yml"):
            text = (WORKFLOWS / filename).read_text(encoding="utf-8")
            self.assertNotIn("cache_fingerprint.mjs", text, filename)

            fp_steps = [
                (name, block)
                for name, block in _step_blocks(text)
                if "id: cache-fingerprint" in block
            ]
            expected = 4 if filename == "build.yml" else 1
            self.assertEqual(len(fp_steps), expected, filename)
            self.assertEqual(len(fp_steps), text.count("id: cache-fingerprint"), filename)

            for name, block in fp_steps:
                self.assertRegex(name, r"^Check .+ for content changes$", name)
                if_match = re.search(r"(?m)^        if: ([^\n]+)$", block)
                self.assertIsNotNone(if_match, name)
                condition = if_match.group(1)
                self.assertIn("success()", condition, name)
                self.assertNotIn("always()", condition, name)
                self.assertTrue(
                    "github.event_name != 'pull_request'" in condition
                    or "github.event.repository.default_branch" in condition,
                    name,
                )
                self.assertNotIn("node ", block, name)
                self.assertIn("cache_fingerprint.py", block, name)
                self.assertIn("-B", block, name)

                if "Windows" in name:
                    self.assertIn("shell: pwsh", block, name)
                else:
                    self.assertIn("shell: bash", block, name)

                if filename == "ci-p2p-tests.yml":
                    self.assertIn("--mode gnu-ccache", block, name)

    def test_package_saves_do_not_seed_on_failed_preparation(self):
        text = (WORKFLOWS / "build.yml").read_text(encoding="utf-8")
        for name in ("Save Xmake delta packages cache", "Save Xmake packages cache"):
            matches = re.findall(
                r"name: " + re.escape(name) + r"\n        if: ([^\n]+)", text
            )
            self.assertEqual(
                len(matches), 2 if name == "Save Xmake packages cache" else 1
            )
            for condition in matches:
                self.assertIn("success()", condition)
                self.assertNotIn("always()", condition)

    def test_explicit_pr_writes_are_guarded(self):
        for filename in (
            "build-android.yml",
            "build-harmony.yml",
            "build-ios.yml",
            "ci-p2p-tests.yml",
        ):
            text = (WORKFLOWS / filename).read_text(encoding="utf-8")
            for save in re.finditer(r"uses: actions/cache/save@v\d+", text):
                before = text[: save.start()].rsplit("- name:", 1)[-1]
                self.assertIn("github.event_name != 'pull_request'", before, filename)
                if filename == "ci-p2p-tests.yml":
                    self.assertIn("success()", before, filename)
            self.assertNotIn("uses: actions/cache@v", text, filename)
            self.assertNotIn("cache: pip", text, filename)

    def test_automatic_toolchain_caches_off_for_prs(self):
        for filename in (
            "build-android.yml",
            "build-harmony.yml",
            "build-ios.yml",
            "../actions/ensure-xmake/action.yml",
        ):
            text = (WORKFLOWS / filename).read_text(encoding="utf-8")
            for name in ("actions-cache-folder", "actions-cache-key"):
                matches = re.findall(r"^\s+" + name + r": ([^\n]+)", text, re.M)
                self.assertEqual(len(matches), 1, (filename, name))
                self.assertIn("github.event_name != 'pull_request'", matches[0])

    def test_compiler_cache_fingerprint_follows_upstream_lru_pruning(self):
        text = (WORKFLOWS / "build.yml").read_text(encoding="utf-8")
        blocks = _step_blocks(text)
        for platform in ("Linux", "Windows", "macOS", "Android"):
            prune_indices = [
                idx
                for idx, (name, _) in enumerate(blocks)
                if re.match(
                    r"^Prune " + re.escape(platform) + r" .+Xmake build\.ccache", name
                )
            ]
            self.assertEqual(len(prune_indices), 1, platform)
            idx = prune_indices[0]
            _, prune_block = blocks[idx]
            self.assertIn("if: always()", prune_block, platform)

            check_name, _ = blocks[idx + 1]
            save_name, _ = blocks[idx + 2]
            self.assertTrue(
                check_name.startswith(f"Check pruned {platform} ccache"),
                (platform, check_name),
            )
            self.assertTrue(save_name.startswith("Save "), (platform, save_name))

    def test_harmony_native_pkg_save_follows_build_step(self):
        text = (WORKFLOWS / "build-harmony.yml").read_text(encoding="utf-8")
        blocks = _step_blocks(text)
        names = [name for name, _ in blocks]

        self.assertIn("Restore native dependency packages", names)
        self.assertIn("Build and verify the unsigned HAP", names)
        self.assertIn("Save native dependency packages", names)

        restore_idx = names.index("Restore native dependency packages")
        build_idx = names.index("Build and verify the unsigned HAP")
        save_idx = names.index("Save native dependency packages")

        self.assertLess(restore_idx, build_idx)
        self.assertGreater(
            save_idx,
            build_idx,
            "Save native dependency packages must run after Build and verify the unsigned HAP",
        )

        _, save_block = blocks[save_idx]
        if_match = re.search(r"(?m)^        if: ([^\n]+)$", save_block)
        self.assertIsNotNone(if_match)
        condition = if_match.group(1)
        self.assertIn("success()", condition)
        self.assertIn("github.event_name != 'pull_request'", condition)
        self.assertIn("steps.native-pkg-cache.outputs.cache-hit != 'true'", condition)


if __name__ == "__main__":
    unittest.main()
