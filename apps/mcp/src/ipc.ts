import { randomBytes } from "node:crypto";
import { chmodSync, lstatSync, mkdirSync, mkdtempSync, realpathSync } from "node:fs";
import { chmod, mkdir, mkdtemp, readFile, readdir } from "node:fs/promises";
import { createConnection, type Socket } from "node:net";
import { tmpdir } from "node:os";
import { basename, dirname, isAbsolute, join, resolve, sep } from "node:path";

export type IpcKind = "browser" | "terminal";

export interface PrivateIpcEndpoint {
  endpoint: string;
  suffix: string;
  cleanupDir?: string;
}

export interface IpcValidationOptions {
  platform?: NodeJS.Platform;
  env?: NodeJS.ProcessEnv;
  uid?: number;
  tmpDir?: string;
}

const WINDOWS_PIPE_PATTERNS: Record<IpcKind, RegExp> = {
  browser: /^\\\\\.\\pipe\\crossdesk-mcp-[a-f0-9-]+$/,
  terminal: /^\\\\\.\\pipe\\crossdesk-terminal-[a-f0-9-]+$/,
};

const POSIX_SOCKET_PATTERNS: Record<IpcKind, RegExp> = {
  browser: /^cd-mcp-[a-f0-9-]+\.sock$/,
  terminal: /^cd-term-[a-f0-9-]+\.sock$/,
};

const POSIX_IPC_TEMP_DIR_PREFIX = "crossdesk-mcp-ipc-";
const POSIX_IPC_TEMP_DIR_PATTERN = /^crossdesk-mcp-ipc-[a-zA-Z0-9_-]+$/;
const POSIX_LAUNCH_DIR_PREFIX = "crossdesk-mcp-launch-";

function resolveUid(options?: IpcValidationOptions): number | undefined {
  if (options?.uid !== undefined) return options.uid;
  return typeof process.getuid === "function" ? process.getuid() : undefined;
}

function getTrustedXdgBase(options?: IpcValidationOptions): string | undefined {
  const env = options?.env ?? process.env;
  const raw = env.XDG_RUNTIME_DIR;
  if (!raw || !isAbsolute(raw) || raw.includes("\0")) return undefined;
  const uid = resolveUid(options);
  try {
    const stat = lstatSync(raw);
    if (stat.isSymbolicLink() || !stat.isDirectory()) return undefined;
    if (uid !== undefined && stat.uid !== uid) return undefined;
    if ((stat.mode & 0o022) !== 0) return undefined;
    return realpathSync(raw);
  } catch {
    return undefined;
  }
}

function ensurePrivateSubdir(dirPath: string, uid?: number): boolean {
  try {
    mkdirSync(dirPath, { recursive: true, mode: 0o700 });
    let stat = lstatSync(dirPath);
    if (stat.isSymbolicLink() || !stat.isDirectory()) return false;
    if (uid !== undefined && stat.uid !== uid) return false;
    if ((stat.mode & 0o077) !== 0) {
      chmodSync(dirPath, 0o700);
      stat = lstatSync(dirPath);
    }
    return !stat.isSymbolicLink() && stat.isDirectory() &&
      (uid === undefined || stat.uid === uid) &&
      (stat.mode & 0o077) === 0;
  } catch {
    return false;
  }
}

function resolveRealTmpDir(options?: IpcValidationOptions): string {
  const base = options?.tmpDir ?? tmpdir();
  try {
    return realpathSync(base);
  } catch {
    return resolve(base);
  }
}

export function createPrivateIpcEndpoint(
  kind: IpcKind,
  options?: IpcValidationOptions,
): PrivateIpcEndpoint {
  const platform = options?.platform ?? process.platform;
  const suffix = randomBytes(16).toString("hex");
  if (platform === "win32") {
    const prefix = kind === "browser" ? "crossdesk-mcp" : "crossdesk-terminal";
    return { endpoint: `\\\\.\\pipe\\${prefix}-${suffix}`, suffix };
  }
  const uid = resolveUid(options);
  const fileName = kind === "browser" ? `cd-mcp-${suffix}.sock` : `cd-term-${suffix}.sock`;
  const xdgBase = getTrustedXdgBase(options);
  if (xdgBase) {
    const xdgDir = join(xdgBase, "crossdesk-mcp");
    if (ensurePrivateSubdir(xdgDir, uid)) {
      const candidate = join(xdgDir, fileName);
      // Keep well below macOS (104) / Linux (108) sun_path limits.
      if (Buffer.byteLength(candidate) < 100) {
        return { endpoint: candidate, suffix };
      }
    }
  }
  const realTmp = resolveRealTmpDir(options);
  const tempDir = mkdtempSync(join(realTmp, POSIX_IPC_TEMP_DIR_PREFIX));
  chmodSync(tempDir, 0o700);
  const stat = lstatSync(tempDir);
  if (stat.isSymbolicLink() || !stat.isDirectory() ||
      (uid !== undefined && stat.uid !== uid) ||
      (stat.mode & 0o077) !== 0) {
    throw new Error("PRIVATE_IPC_DIR_FAILED");
  }
  return {
    endpoint: join(tempDir, fileName),
    suffix,
    cleanupDir: tempDir,
  };
}

export async function createPrivateLaunchDir(
  options?: IpcValidationOptions,
): Promise<string> {
  const platform = options?.platform ?? process.platform;
  if (platform === "win32") {
    return mkdtemp(join(resolveRealTmpDir(options), POSIX_LAUNCH_DIR_PREFIX));
  }
  const uid = resolveUid(options);
  const xdgBase = getTrustedXdgBase(options);
  let parent = resolveRealTmpDir(options);
  if (xdgBase) {
    const xdgDir = join(xdgBase, "crossdesk-mcp");
    try {
      await mkdir(xdgDir, { recursive: true, mode: 0o700 });
      if (ensurePrivateSubdir(xdgDir, uid)) parent = xdgDir;
    } catch {
      /* Fall back to tmpdir. */
    }
  }
  const dir = await mkdtemp(join(parent, POSIX_LAUNCH_DIR_PREFIX));
  await chmod(dir, 0o700);
  const stat = lstatSync(dir);
  if (stat.isSymbolicLink() || !stat.isDirectory() ||
      (uid !== undefined && stat.uid !== uid) ||
      (stat.mode & 0o077) !== 0) {
    throw new Error("PRIVATE_LAUNCH_DIR_FAILED");
  }
  return dir;
}

export function validateIpcEndpoint(
  endpoint: unknown,
  kind: IpcKind,
  options?: IpcValidationOptions,
): string | undefined {
  if (typeof endpoint !== "string" || endpoint.length === 0 || endpoint.length > 256 || endpoint.includes("\0")) {
    return undefined;
  }
  const platform = options?.platform ?? process.platform;
  if (platform === "win32") {
    return WINDOWS_PIPE_PATTERNS[kind].test(endpoint) ? endpoint : undefined;
  }
  if (!isAbsolute(endpoint) || resolve(endpoint) !== endpoint) {
    return undefined;
  }
  const fileName = basename(endpoint);
  if (!POSIX_SOCKET_PATTERNS[kind].test(fileName)) {
    return undefined;
  }
  const parentDir = dirname(endpoint);
  const uid = resolveUid(options);

  let parentStat;
  let sockStat;
  try {
    parentStat = lstatSync(parentDir);
    sockStat = lstatSync(endpoint);
  } catch {
    return undefined;
  }
  if (parentStat.isSymbolicLink() || !parentStat.isDirectory()) return undefined;
  if (uid !== undefined && parentStat.uid !== uid) return undefined;
  if ((parentStat.mode & 0o077) !== 0) return undefined;

  if (sockStat.isSymbolicLink() || !sockStat.isSocket()) return undefined;
  if (uid !== undefined && sockStat.uid !== uid) return undefined;
  if ((sockStat.mode & 0o077) !== 0) return undefined;

  let realParent: string;
  try {
    realParent = realpathSync(parentDir);
  } catch {
    return undefined;
  }
  if (realParent !== parentDir) return undefined;

  const allowedBases: string[] = [];
  const xdgBase = getTrustedXdgBase(options);
  if (xdgBase) allowedBases.push(join(xdgBase, "crossdesk-mcp"));

  const realTmp = resolveRealTmpDir(options);
  const isXdgMatch = allowedBases.some((base) => realParent === base);
  const isTmpPrivateDirMatch =
    dirname(realParent) === realTmp &&
    POSIX_IPC_TEMP_DIR_PATTERN.test(basename(realParent));

  if (!isXdgMatch && !isTmpPrivateDirMatch) {
    return undefined;
  }

  const normalizedEndpoint = realParent + sep + fileName;
  if (normalizedEndpoint !== endpoint) return undefined;
  return endpoint;
}

export function connectValidatedIpc(
  endpoint: unknown,
  kind: IpcKind,
  options?: IpcValidationOptions,
): Socket | undefined {
  const validPath = validateIpcEndpoint(endpoint, kind, options);
  if (!validPath) return undefined;
  // Always pass explicit IPC path option so Node.js can never treat it as TCP host/port.
  return createConnection({ path: validPath });
}

export interface BrowserLauncherReply {
  url: string;
  expires_at_ms: number;
}

export async function requestBrowserIpc(
  directory: string,
  view: string,
  format: "bootstrap" | "launcher",
  expectedOrigin?: string,
  options?: IpcValidationOptions,
): Promise<string | BrowserLauncherReply | undefined> {
  if (typeof view !== "string" || !/^[a-zA-Z0-9_-]{1,128}$/.test(view)) {
    return undefined;
  }
  let entries: string[];
  try {
    entries = await readdir(directory);
  } catch {
    return undefined;
  }
  for (const file of entries) {
    if (!/^run-\d+-[a-zA-Z0-9_-]+\.json$/.test(file)) continue;
    try {
      const descriptor = JSON.parse(await readFile(join(directory, file), "utf8"));
      if (
        !descriptor ||
        typeof descriptor !== "object" ||
        Array.isArray(descriptor) ||
        typeof descriptor.secret !== "string" ||
        descriptor.secret.length < 16 ||
        descriptor.secret.length > 256
      ) {
        continue;
      }
      const socket = connectValidatedIpc(descriptor.endpoint, "browser", options);
      if (!socket) continue;
      const reply = await new Promise<string | BrowserLauncherReply | undefined>((resolvePromise) => {
        let data = "";
        let settled = false;
        const done = (value: string | BrowserLauncherReply | undefined) => {
          if (settled) return;
          settled = true;
          socket.destroy();
          resolvePromise(value);
        };
        socket.setTimeout(5000, () => done(undefined));
        socket.once("error", () => done(undefined));
        socket.once("close", () => done(undefined));
        socket.once("connect", () => {
          socket.write(
            JSON.stringify({
              secret: descriptor.secret,
              view_id: view,
              ...(format === "launcher" ? { format: "launcher" } : {}),
            }) + "\n",
          );
        });
        socket.on("data", (part) => {
          data += part.toString("utf8");
          if (data.length > 2048) done(undefined);
        });
        socket.once("end", () => {
          try {
            const result = JSON.parse(data);
            if (!result?.ok || typeof result.url !== "string") return done(undefined);
            if (format === "launcher") {
              if (!/^http:\/\/127\.0\.0\.1:\d+\/launch\/[a-zA-Z0-9_-]{32,128}$/.test(result.url)) {
                return done(undefined);
              }
              const parsed = new URL(result.url);
              if (expectedOrigin && parsed.origin !== expectedOrigin) return done(undefined);
              const expiresAt = typeof result.expires_at_ms === "number" && Number.isFinite(result.expires_at_ms)
                ? result.expires_at_ms
                : Date.now() + 30000;
              return done({ url: parsed.href, expires_at_ms: expiresAt });
            }
            if (!/^http:\/\/127\.0\.0\.1:\d+\/#bootstrap=[a-zA-Z0-9_-]+$/.test(result.url)) {
              return done(undefined);
            }
            if (expectedOrigin && new URL(result.url).origin !== expectedOrigin) {
              return done(undefined);
            }
            return done(result.url);
          } catch {
            return done(undefined);
          }
        });
      });
      if (reply) return reply;
    } catch {
      /* Another MCP instance may have exited. */
    }
  }
  return undefined;
}
