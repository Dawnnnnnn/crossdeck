import { lstatSync, readdirSync, realpathSync } from "node:fs";
import { homedir } from "node:os";
import {
  basename,
  delimiter,
  dirname,
  isAbsolute,
  join,
  parse as parsePath,
  relative,
  resolve,
  sep,
} from "node:path";
import { Failure } from "./common.js";

const SENSITIVE_DIR_SEGMENTS = new Set([
  ".ssh",
  ".gnupg",
  ".aws",
  "launchagents",
  "launchdaemons",
  "startup",
  ".crossdesk",
  ".crossdeck",
]);

const SENSITIVE_SEGMENT_SEQUENCES: readonly (readonly string[])[] = [
  [".config", "autostart"],
  [".config", "crossdesk"],
  [".config", "crossdeck"],
  [".config", "fish"],
  ["library", "application support", "crossdesk"],
  ["library", "application support", "crossdeck"],
  ["appdata", "roaming", "crossdesk"],
  ["appdata", "local", "crossdesk"],
  ["appdata", "roaming", "crossdeck"],
  ["appdata", "local", "crossdeck"],
  ["start menu", "programs", "startup"],
];

const SENSITIVE_FILE_NAMES = new Set([
  ".bashrc",
  ".bash_profile",
  ".bash_login",
  ".bash_logout",
  ".profile",
  ".zshrc",
  ".zprofile",
  ".zshenv",
  ".zlogin",
  ".zlogout",
  ".cshrc",
  ".tcshrc",
  ".kshrc",
  ".fishrc",
  "config.fish",
]);

const POSIX_SENSITIVE_SYSTEM_ROOTS = [
  "/etc",
  "/proc",
  "/sys",
  "/dev",
  "/root",
  "/boot",
  "/run",
  "/var/run",
];

const WINDOWS_SENSITIVE_SYSTEM_SEGMENTS = new Set([
  "windows",
  "programdata",
]);

const MAX_DIR_SCAN_ENTRIES = 4096;
const MAX_DIR_SCAN_DEPTH = 64;

export interface FileSandboxOptions {
  allowedRoots?: string[];
  configDir?: string;
  env?: NodeJS.ProcessEnv;
  homeDir?: string;
  platform?: NodeJS.Platform;
}

function normalizeForComparison(p: string, platform: NodeJS.Platform): string {
  return platform === "win32" || platform === "darwin" ? p.toLowerCase() : p;
}

function splitNormalizedSegments(p: string): string[] {
  return p
    .split(/[\\/]+/)
    .filter((segment) => segment.length > 0)
    .map((segment) => segment.toLowerCase());
}

function isFilesystemRoot(p: string): boolean {
  const parsed = parsePath(p);
  return parsed.root === p || parsed.root === p + sep;
}

export function isSubPath(
  rootPath: string,
  targetPath: string,
  platform: NodeJS.Platform = process.platform,
): boolean {
  const normRoot = normalizeForComparison(rootPath, platform);
  const normTarget = normalizeForComparison(targetPath, platform);
  const rel = relative(normRoot, normTarget);
  return rel === "" || (!rel.startsWith("..") && !isAbsolute(rel));
}

/**
 * Resolves a path via realpath while supporting not-yet-created leaf/descendant
 * targets by resolving the closest existing ancestor with realpathSync and
 * re-attaching the remaining path segments.
 */
export function resolveCanonicalPath(
  inputPath: string,
  requireExisting = false,
): string {
  if (typeof inputPath !== "string" || inputPath.length === 0 || inputPath.length > 4096 || inputPath.includes("\0")) {
    throw new Failure("FILE_PATH_DENIED", false, false, "invalid_path");
  }
  if (!isAbsolute(inputPath)) {
    throw new Failure("FILE_PATH_DENIED", false, false, "absolute_path_required");
  }
  const normalized = resolve(inputPath);
  try {
    return realpathSync(normalized);
  } catch (error) {
    const code = (error as NodeJS.ErrnoException).code;
    if (requireExisting || code !== "ENOENT") {
      throw new Failure(
        "FILE_PATH_DENIED",
        false,
        false,
        code === "ENOENT" ? "path_not_found" : "path_unresolvable",
      );
    }
  }

  const missingParts: string[] = [];
  let cursor = normalized;
  while (true) {
    const parent = dirname(cursor);
    if (parent === cursor) {
      throw new Failure("FILE_PATH_DENIED", false, false, "path_unresolvable");
    }
    missingParts.unshift(basename(cursor));
    cursor = parent;
    try {
      const realAncestor = realpathSync(cursor);
      return join(realAncestor, ...missingParts);
    } catch (error) {
      const code = (error as NodeJS.ErrnoException).code;
      if (code !== "ENOENT") {
        throw new Failure("FILE_PATH_DENIED", false, false, "path_unresolvable");
      }
    }
  }
}

export function parseConfiguredFileRoots(
  explicitRoots?: string[],
  env: NodeJS.ProcessEnv = process.env,
): string[] | undefined {
  if (explicitRoots && explicitRoots.length > 0) {
    return explicitRoots.map((entry) => entry.trim()).filter((entry) => entry.length > 0);
  }
  const rawEnv = env.CROSSDECK_MCP_FILE_ROOTS ?? env.CROSSDESK_MCP_FILE_ROOTS;
  if (rawEnv !== undefined) {
    return rawEnv
      .split(delimiter)
      .map((entry) => entry.trim())
      .filter((entry) => entry.length > 0);
  }
  return undefined;
}

export function defaultFileTransferRoot(homeDir: string = homedir()): string {
  return join(homeDir, "CrossDesk-Transfers");
}

export class FileTransferSandbox {
  readonly allowedRoots: readonly string[];
  private readonly blockedConfigDirs: readonly string[];
  private readonly platform: NodeJS.Platform;

  constructor(options: FileSandboxOptions = {}) {
    this.platform = options.platform ?? process.platform;
    const home = options.homeDir ?? homedir();
    const blocked: string[] = [];

    if (options.configDir) {
      try {
        const canonicalConfig = resolveCanonicalPath(options.configDir, false);
        blocked.push(canonicalConfig);
        const parent = dirname(canonicalConfig);
        const parentName = basename(parent).toLowerCase();
        if (parentName === "crossdesk" || parentName === "crossdeck") {
          blocked.push(parent);
        }
      } catch {
        /* Ignore unresolvable optional configDir. */
      }
    }
    this.blockedConfigDirs = blocked;

    const configured = parseConfiguredFileRoots(options.allowedRoots, options.env);
    const candidates = configured ?? [defaultFileTransferRoot(home)];

    const resolvedRoots: string[] = [];
    for (const candidate of candidates) {
      try {
        const canonical = resolveCanonicalPath(candidate, false);
        if (isFilesystemRoot(canonical)) continue;
        if (this.isSensitivePath(canonical)) continue;
        if (!resolvedRoots.some((existing) => normalizeForComparison(existing, this.platform) === normalizeForComparison(canonical, this.platform))) {
          resolvedRoots.push(canonical);
        }
      } catch {
        /* Invalid or unresolvable roots are skipped (fail-closed). */
      }
    }
    this.allowedRoots = resolvedRoots;
  }

  isSensitivePath(canonicalPath: string): boolean {
    if (isFilesystemRoot(canonicalPath)) return true;

    for (const configDir of this.blockedConfigDirs) {
      if (isSubPath(configDir, canonicalPath, this.platform)) {
        return true;
      }
    }

    if (this.platform !== "win32") {
      for (const sysRoot of POSIX_SENSITIVE_SYSTEM_ROOTS) {
        if (isSubPath(sysRoot, canonicalPath, this.platform)) {
          return true;
        }
      }
    }

    const segments = splitNormalizedSegments(canonicalPath);
    if (segments.length === 0) return true;

    if (this.platform === "win32" && segments.length >= 2) {
      // segments[0] is drive like "c:"
      if (WINDOWS_SENSITIVE_SYSTEM_SEGMENTS.has(segments[1]!)) {
        return true;
      }
    }

    for (const segment of segments) {
      if (SENSITIVE_DIR_SEGMENTS.has(segment)) return true;
    }

    const leaf = segments[segments.length - 1]!;
    if (SENSITIVE_FILE_NAMES.has(leaf)) return true;

    for (const sequence of SENSITIVE_SEGMENT_SEQUENCES) {
      if (segments.length < sequence.length) continue;
      for (let i = 0; i <= segments.length - sequence.length; i++) {
        let matched = true;
        for (let j = 0; j < sequence.length; j++) {
          if (segments[i + j] !== sequence[j]) {
            matched = false;
            break;
          }
        }
        if (matched) return true;
      }
    }

    return false;
  }

  private findMatchingRoot(canonicalPath: string): string | undefined {
    for (const root of this.allowedRoots) {
      if (isSubPath(root, canonicalPath, this.platform)) {
        return root;
      }
    }
    return undefined;
  }

  private scanDirectorySymlinks(dirPath: string, rootPath: string): void {
    const stack: Array<{ path: string; depth: number }> = [{ path: dirPath, depth: 0 }];
    let visited = 0;

    while (stack.length > 0) {
      const current = stack.pop()!;
      if (current.depth > MAX_DIR_SCAN_DEPTH) {
        throw new Failure("FILE_PATH_DENIED", false, false, "directory_depth_exceeded");
      }
      let entries;
      try {
        entries = readdirSync(current.path, { withFileTypes: true });
      } catch {
        throw new Failure("FILE_PATH_DENIED", false, false, "path_unresolvable");
      }
      for (const entry of entries) {
        visited++;
        if (visited > MAX_DIR_SCAN_ENTRIES) {
          throw new Failure("FILE_PATH_DENIED", false, false, "directory_entries_exceeded");
        }
        const entryPath = join(current.path, entry.name);
        if (this.isSensitivePath(entryPath)) {
          throw new Failure("FILE_PATH_DENIED", false, false, "sensitive_path_blocked");
        }
        if (entry.isSymbolicLink()) {
          const target = resolveCanonicalPath(entryPath, true);
          if (!isSubPath(rootPath, target, this.platform)) {
            throw new Failure("FILE_PATH_DENIED", false, false, "symlink_escape_blocked");
          }
          if (this.isSensitivePath(target)) {
            throw new Failure("FILE_PATH_DENIED", false, false, "sensitive_path_blocked");
          }
        } else if (entry.isDirectory()) {
          stack.push({ path: entryPath, depth: current.depth + 1 });
        }
      }
    }
  }

  validateLocalPath(inputPath: string, direction: "upload" | "download"): string {
    if (this.allowedRoots.length === 0) {
      throw new Failure("FILE_PATH_DENIED", false, false, "no_allowed_file_roots");
    }

    const canonical = resolveCanonicalPath(inputPath, direction === "upload");
    if (this.isSensitivePath(canonical)) {
      throw new Failure("FILE_PATH_DENIED", false, false, "sensitive_path_blocked");
    }

    const matchedRoot = this.findMatchingRoot(canonical);
    if (!matchedRoot) {
      throw new Failure("FILE_PATH_DENIED", false, false, "outside_allowed_roots");
    }

    // Also check lexical resolved path against sensitive blacklist so a symlink
    // named ".ssh" inside an allowed root or targeting sensitive locations cannot slip through.
    const lexical = resolve(inputPath);
    if (this.isSensitivePath(lexical)) {
      throw new Failure("FILE_PATH_DENIED", false, false, "sensitive_path_blocked");
    }

    if (direction === "upload") {
      let stat;
      try {
        stat = lstatSync(canonical);
      } catch {
        throw new Failure("FILE_PATH_DENIED", false, false, "path_not_found");
      }
      if (stat.isDirectory()) {
        this.scanDirectorySymlinks(canonical, matchedRoot);
      }
    }

    return canonical;
  }

  validateTransfer(
    direction: "upload" | "download",
    paths: string[],
    destination: string,
  ): { paths: string[]; destination: string } {
    if (direction === "upload") {
      const validatedPaths = paths.map((item) => this.validateLocalPath(item, "upload"));
      return { paths: validatedPaths, destination };
    }
    const validatedDestination = this.validateLocalPath(destination, "download");
    return { paths, destination: validatedDestination };
  }
}
