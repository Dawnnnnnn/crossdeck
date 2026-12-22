import assert from "node:assert/strict";
import { mkdtempSync, mkdirSync, rmSync, symlinkSync, utimesSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import test from "node:test";
import { MARKER, checkFingerprint, contentFingerprint } from "./cache_fingerprint.mjs";

function fixture(t) {
  const root = mkdtempSync(path.join(tmpdir(), "crossdeck-cache-"));
  t.after(() => rmSync(root, { recursive: true, force: true }));
  mkdirSync(path.join(root, "ab"));
  writeFileSync(path.join(root, "ab", "object"), Buffer.alloc(100 * 1024, 0x5a));
  writeFileSync(path.join(root, "ab", "object.txt"), "warning text\n");
  return root;
}

test("first run writes a marker; an identical second run does not save", (t) => {
  const root = fixture(t);
  const first = checkFingerprint(root);
  assert.equal(first.changed, true);
  assert.equal(first.previous, "none");
  const second = checkFingerprint(root);
  assert.equal(second.changed, false);
  assert.equal(second.digest, first.digest);
  assert.match(first.digest, /^[0-9a-f]{64}$/);
});

test("legacy cache without a marker is saved once", (t) => {
  const root = fixture(t);
  assert.equal(checkFingerprint(root).changed, true);
  rmSync(path.join(root, MARKER));
  assert.equal(checkFingerprint(root).changed, true);
  assert.equal(checkFingerprint(root).changed, false);
});

test("same-size content changes and new object files invalidate the marker", (t) => {
  const root = fixture(t);
  checkFingerprint(root);
  const object = path.join(root, "ab", "object");
  const sameSize = Buffer.alloc(100 * 1024, 0x5a);
  sameSize[100] = 0x5b;
  writeFileSync(object, sameSize);
  assert.equal(checkFingerprint(root).changed, true);
  assert.equal(checkFingerprint(root).changed, false);
  writeFileSync(path.join(root, "cd"), "new cached object");
  assert.equal(checkFingerprint(root).changed, true);
});

test("mtime-only changes and marker content do not cause churn", (t) => {
  const root = fixture(t);
  const first = contentFingerprint(root);
  writeFileSync(path.join(root, MARKER), "arbitrary old marker");
  const object = path.join(root, "ab", "object");
  utimesSync(object, new Date(1000000000), new Date(1000000000));
  assert.equal(contentFingerprint(root), first);
  assert.equal(checkFingerprint(root).changed, true);
  assert.equal(checkFingerprint(root).changed, false);
});

test("renaming a cached object changes identity", (t) => {
  const root = fixture(t);
  const original = contentFingerprint(root);
  writeFileSync(path.join(root, "ab", "renamed"), "warning text\n");
  rmSync(path.join(root, "ab", "object.txt"));
  assert.notEqual(contentFingerprint(root), original);
});

test("symlinks are not silently followed or ignored", (t) => {
  const root = fixture(t);
  writeFileSync(path.join(root, "ab", "link"), "target");
  rmSync(path.join(root, "ab", "link"));
  // Some Windows environments cannot create symlinks without elevation.
  try {
    symlinkSync("object", path.join(root, "ab", "link"));
  } catch (error) {
    if (error.code === "EPERM" || error.code === "EACCES") return t.skip("symlink permission unavailable");
    throw error;
  }
  assert.throws(() => contentFingerprint(root), /unsupported cache entry type/);
});
