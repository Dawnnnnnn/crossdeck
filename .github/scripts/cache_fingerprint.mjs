#!/usr/bin/env node
// Content identity for compiler-cache directories. Run after a build, before
// actions/cache/save; the marker is part of the cache, not of its fingerprint.

import { createHash } from "node:crypto";
import {
  appendFileSync,
  closeSync,
  lstatSync,
  openSync,
  readFileSync,
  readSync,
  readdirSync,
  writeFileSync,
} from "node:fs";
import path from "node:path";
import { pathToFileURL } from "node:url";

export const MARKER = ".crossdesk-cache-fingerprint-v1";
const DOMAIN = "crossdesk-cache-fingerprint-v1\0";

function walk(root, dir, files) {
  for (const entry of readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    const relative = path.relative(root, full).split(path.sep).join("/");
    if (relative === MARKER) continue;
    if (entry.isDirectory()) {
      walk(root, full, files);
    } else if (entry.isFile()) {
      files.push({ full, relative, size: lstatSync(full).size });
    } else {
      // A fingerprint that silently ignored symlinks or devices could treat
      // two different caches as equal. Let the caller fall back to saving.
      throw new Error(`unsupported cache entry type: ${relative}`);
    }
  }
}

/** Hash names and bytes, but not archive metadata such as mtime or owner. */
export function contentFingerprint(root) {
  const files = [];
  walk(root, root, files);
  files.sort((a, b) => (a.relative < b.relative ? -1 : a.relative > b.relative ? 1 : 0));
  const hash = createHash("sha256").update(DOMAIN);
  const buffer = Buffer.allocUnsafe(1024 * 1024);
  for (const file of files) {
    const name = Buffer.from(file.relative, "utf8");
    hash.update("file\0").update(String(name.length)).update("\0").update(name)
      .update("\0").update(String(file.size)).update("\0");
    const fd = openSync(file.full, "r");
    let remaining = file.size;
    try {
      while (remaining > 0) {
        const count = readSync(fd, buffer, 0, Math.min(buffer.length, remaining), null);
        if (count === 0) throw new Error(`cache file changed size while hashing: ${file.relative}`);
        hash.update(buffer.subarray(0, count));
        remaining -= count;
      }
    } finally {
      closeSync(fd);
    }
  }
  return hash.digest("hex");
}

/**
 * Compare against the marker restored with the previous cache. Write the new
 * marker only when a save is needed. A missing marker (legacy cache) always
 * causes one save to establish deduplication metadata.
 */
export function checkFingerprint(root) {
  const marker = path.join(root, MARKER);
  const digest = contentFingerprint(root);
  const value = `sha256:${digest}\n`;
  let previous = null;
  try {
    previous = readFileSync(marker, "utf8");
  } catch (error) {
    if (error.code !== "ENOENT") throw error;
  }
  const changed = previous !== value;
  if (changed) writeFileSync(marker, value, "utf8");
  return { changed, digest, previous: previous === null ? "none" : "different" };
}

function main(argv) {
  const option = argv.indexOf("--directory");
  if (option < 0 || !argv[option + 1]) throw new Error("usage: cache_fingerprint.mjs --directory DIR");
  let result;
  try {
    result = checkFingerprint(argv[option + 1]);
  } catch (error) {
    // Cache maintenance must never turn a successful build into a failed job.
    // Without a valid comparison, retain the old behavior and attempt the save.
    console.warn(`Cache fingerprint skipped: ${String(error.message).replace(/[\r\n]+/g, " ")}`);
    result = { changed: true, digest: "unavailable", previous: "unavailable" };
  }
  console.log(`Cache content ${result.changed ? "changed" : "unchanged"}; fingerprint sha256:${result.digest}`);
  if (process.env.GITHUB_OUTPUT) {
    appendFileSync(process.env.GITHUB_OUTPUT, `changed=${result.changed}\n`, "utf8");
  }
}

if (process.argv[1] && import.meta.url === pathToFileURL(path.resolve(process.argv[1])).href) {
  main(process.argv.slice(2));
}
