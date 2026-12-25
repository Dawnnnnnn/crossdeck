import test from "node:test";
import assert from "node:assert/strict";
import { createRequire } from "node:module";
import { createServer as createNetServer } from "node:net";
import {
  chmodSync,
  existsSync,
  lstatSync,
  mkdirSync,
  mkdtempSync,
  readFileSync,
  rmSync,
  symlinkSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { setTimeout as delay } from "node:timers/promises";

import { Client, InMemoryTransport } from "@modelcontextprotocol/client";

import { BrowserPanel, pairBrowser, pairBrowserLauncher } from "../dist/browser.js";
import { signalingAddress } from "../dist/common.js";
import { FileTransferSandbox } from "../dist/file-sandbox.js";
import { createPrivateIpcEndpoint, validateIpcEndpoint } from "../dist/ipc.js";
import { createServer } from "../dist/server.js";
import { Sessions } from "../dist/sessions.js";
import { DeviceStore } from "../dist/store.js";
import { TerminalClient, TerminalPanel } from "../dist/terminal.js";
import { apply as applySidebar } from "../integrations/deepseek-harness/src/host.js";

const require = createRequire(import.meta.url);

function makeTempDir(prefix) {
  return mkdtempSync(join(tmpdir(), prefix));
}

function assertNoLaunchSecretsInPayload(payload) {
  const serialized = JSON.stringify(payload);
  assert.equal("browser_launch_url" in (payload.structuredContent ?? payload), false);
  assert.equal("browser_launch_expires_in_ms" in (payload.structuredContent ?? payload), false);
  assert.equal("browser_launch_expires_at_ms" in (payload.structuredContent ?? payload), false);
  assert.doesNotMatch(serialized, /browser_launch_url/);
  assert.doesNotMatch(serialized, /\/launch\//);
  assert.doesNotMatch(serialized, /#bootstrap=/);
  assert.doesNotMatch(serialized, /open\.html/);
  assert.doesNotMatch(serialized, /file:\/\//);
  assert.doesNotMatch(serialized, /crossdesk-mcp-launch-/);
}

async function createLinkedMcpClient(server, clientInfo = { name: "test-client", version: "1.0.0" }) {
  const [clientTransport, serverTransport] = InMemoryTransport.createLinkedPair();
  await server.connect(serverTransport);
  const client = new Client(clientInfo, { capabilities: {} });
  await client.connect(clientTransport);
  return {
    client,
    close: async () => {
      await client.close();
      await server.close();
    },
  };
}

// ============================================================================
// Suite 1: SEC-P1-14 — Browser launch token isolation & DSH sidebar auth
// ============================================================================

test("SEC-P1-14: BrowserPanel & MCP tool outputs never expose launch URLs, open.html, or bootstrap tokens", async () => {
  const configDir = makeTempDir("cd-mcp-test-cfg-");
  const launchedTargets = [];
  const store = new DeviceStore(configDir);
  await store.initialize();
  const sessions = new Sessions(store, "browser");
  const browser = new BrowserPanel(sessions, "auto", {
    openUrl: async (url) => {
      launchedTargets.push(url);
      return true;
    },
    directLaunchTtlMs: 5000,
    postLoadTtlMs: 120,
  });
  const terminal = new TerminalPanel(sessions);

  try {
    // 1. Codex / generic host mode via MCP tool call
    const mcpServer = createServer(sessions, browser, terminal);
    const linked = await createLinkedMcpClient(mcpServer, {
      name: "codex-mcp-client",
      version: "1.0.0",
    });
    try {
      const openResult = await linked.client.callTool({
        name: "crossdesk_open",
        arguments: {},
      });
      assert.equal(openResult.isError, undefined);
      assertNoLaunchSecretsInPayload(openResult);
      assert.equal(openResult.structuredContent.browser_opened, true);
      assert.equal(openResult.structuredContent.browser_launch_channel, "direct_host");
      assert.match(openResult.structuredContent.browser_url, /^http:\/\/127\.0\.0\.1:\d+$/);

      // Host process received a private file://.../open.html launch target.
      assert.equal(launchedTargets.length, 1);
      const launchFilePath = fileURLToPath(launchedTargets[0]);
      assert.equal(existsSync(launchFilePath), true);
      if (process.platform !== "win32") {
        assert.equal(lstatSync(dirname(launchFilePath)).mode & 0o777, 0o700);
        assert.equal(lstatSync(launchFilePath).mode & 0o777, 0o600);
      }
      const html = readFileSync(launchFilePath, "utf8");
      assert.doesNotMatch(html, /#bootstrap=/);
      const match = html.match(/url=(http:\/\/127\.0\.0\.1:\d+\/launch\/[a-zA-Z0-9_-]+)/);
      assert.ok(match?.[1], "launch HTML must point to single-use /launch/<token>");
      const launcherUrl = match[1];

      // Simulate browser loading /launch/<token>.
      const resp1 = await fetch(launcherUrl, { redirect: "manual" });
      assert.equal(resp1.status, 302);
      const location = resp1.headers.get("location");
      assert.match(location ?? "", /^http:\/\/127\.0\.0\.1:\d+\/#bootstrap=[a-zA-Z0-9_-]+$/);

      // Launch file & directory must be destroyed immediately after /launch/ loads.
      assert.equal(existsSync(launchFilePath), false);
      assert.equal(existsSync(dirname(launchFilePath)), false);

      // Replaying /launch/<token> must fail with 410.
      const resp2 = await fetch(launcherUrl, { redirect: "manual" });
      assert.equal(resp2.status, 410);

      // Wait past postLoadTtlMs without calling /api/bootstrap: bootstrap key expires rapidly.
      const bootstrapKey = location.split("#bootstrap=")[1];
      const origin = new URL(launcherUrl).origin;
      await delay(200);
      const expiredBootstrap = await fetch(`${origin}/api/bootstrap`, {
        method: "POST",
        headers: {
          "content-type": "application/json",
          origin,
        },
        body: JSON.stringify({ token: bootstrapKey }),
      });
      assert.equal(expiredBootstrap.status, 400);
      const expiredBody = await expiredBootstrap.json();
      assert.equal(expiredBody.error?.code, "PAIRING_REQUIRED");

      // Reissue via crossdesk_open_browser and complete legitimate bootstrap once.
      const reopenResult = await linked.client.callTool({
        name: "crossdesk_open_browser",
        arguments: { view_id: openResult.structuredContent.view_id },
      });
      assertNoLaunchSecretsInPayload(reopenResult);
      assert.equal(launchedTargets.length, 2);
      const html2 = readFileSync(fileURLToPath(launchedTargets[1]), "utf8");
      const launcherUrl2 = html2.match(/url=(http:\/\/127\.0\.0\.1:\d+\/launch\/[a-zA-Z0-9_-]+)/)[1];
      const r302 = await fetch(launcherUrl2, { redirect: "manual" });
      assert.equal(r302.status, 302);
      const key2 = r302.headers.get("location").split("#bootstrap=")[1];
      const okBootstrap = await fetch(`${origin}/api/bootstrap`, {
        method: "POST",
        headers: {
          "content-type": "application/json",
          origin,
        },
        body: JSON.stringify({ token: key2 }),
      });
      assert.equal(okBootstrap.status, 200);
      assert.ok(okBootstrap.headers.get("set-cookie")?.includes("HttpOnly"));

      // Second bootstrap with same token is rejected (single-use).
      const replayBootstrap = await fetch(`${origin}/api/bootstrap`, {
        method: "POST",
        headers: {
          "content-type": "application/json",
          origin,
        },
        body: JSON.stringify({ token: key2 }),
      });
      assert.equal(replayBootstrap.status, 400);
    } finally {
      await linked.close();
    }

    // 2. DeepSeek Harness mode via MCP tool call must also strip all tokens.
    const dshServer = createServer(sessions, browser, terminal);
    const dshLinked = await createLinkedMcpClient(dshServer, {
      name: "dsh-mcp-client",
      version: "1.0.0",
    });
    try {
      const dshResult = await dshLinked.client.callTool({
        name: "crossdesk_open",
        arguments: {},
      });
      assert.equal(dshResult.isError, undefined);
      assertNoLaunchSecretsInPayload(dshResult);
      assert.equal(dshResult.structuredContent.browser_host, "deepseek-harness");
      assert.equal(dshResult.structuredContent.browser_launch_channel, "private_ipc");
      assert.equal(dshResult.structuredContent.browser_opened, false);
    } finally {
      await dshLinked.close();
    }
  } finally {
    await terminal.close();
    await browser.close();
    await sessions.close();
    rmSync(configDir, { recursive: true, force: true });
  }
});

test("SEC-P1-14: Failed host browser open immediately destroys launch file and token", async () => {
  const configDir = makeTempDir("cd-mcp-test-failopen-");
  let seenFile;
  const store = new DeviceStore(configDir);
  await store.initialize();
  const sessions = new Sessions(store, "browser");
  const browser = new BrowserPanel(sessions, "system", {
    openUrl: async (url) => {
      seenFile = fileURLToPath(url);
      return false;
    },
  });

  try {
    const view = sessions.create("browser");
    const result = await browser.open(view);
    assertNoLaunchSecretsInPayload(result);
    assert.equal(result.browser_opened, false);
    assert.ok(seenFile);
    assert.equal(existsSync(seenFile), false);
    assert.equal(existsSync(dirname(seenFile)), false);
  } finally {
    await browser.close();
    await sessions.close();
    rmSync(configDir, { recursive: true, force: true });
  }
});

test("SEC-P1-14: DeepSeek Harness host.js pairs via private IPC and enforces session_id auth binding", async () => {
  const configDir = makeTempDir("cd-mcp-test-dsh-");
  const store = new DeviceStore(configDir);
  await store.initialize();
  const sessions = new Sessions(store, "browser");
  const browser = new BrowserPanel(sessions, "host");

  const listeners = new Map();
  let registeredRoute;
  const cleanups = [];
  const fakeCtx = {
    on(event, fn) {
      listeners.set(event, fn);
    },
    effect(fn) {
      cleanups.push(fn());
    },
    connection: {
      fetch: {
        register(spec) {
          registeredRoute = spec;
        },
      },
    },
  };

  try {
    applySidebar(fakeCtx, { serverName: "crossdesk", configDir });
    assert.ok(registeredRoute);
    assert.equal(registeredRoute.path, "/api/crossdesk.sidebar");

    const view = sessions.create("browser");
    const toolStructured = await browser.open(view, "deepseek-harness");
    assertNoLaunchSecretsInPayload(toolStructured);

    // Emit tools/result with session-A owned by user-A.
    const onToolResult = listeners.get("tools/result");
    assert.ok(onToolResult);
    onToolResult(
      {
        name: "mcp__crossdesk__crossdesk_open",
        agent: { session: { id: "session-A", userId: "user-A" } },
      },
      { isError: false, value: { structuredContent: toolStructured } },
    );

    // Give async private IPC pairing a moment to settle.
    await delay(100);

    const makeReq = (body, extraHeaders = {}) =>
      new Request("http://127.0.0.1:4000/api/crossdesk.sidebar", {
        method: "POST",
        headers: {
          "content-type": "application/json",
          origin: "http://127.0.0.1:4000",
          "sec-fetch-site": "same-origin",
          ...extraHeaders,
        },
        body: JSON.stringify(body),
      });

    const clientId = "client_1234567890abcdef";

    // 1. Missing host auth context -> 401
    const unauth = await registeredRoute.fetch(
      makeReq({ action: "poll", session_id: "session-A", client_id: clientId }),
      undefined,
    );
    assert.equal(unauth.status, 401);

    // 2. Explicit authenticated: false -> 401
    const explicitUnauth = await registeredRoute.fetch(
      makeReq({ action: "poll", session_id: "session-A", client_id: clientId }),
      { auth: { authenticated: false, userId: "user-A", sessionId: "session-A" } },
    );
    assert.equal(explicitUnauth.status, 401);

    // 3. Cross-session poll (bound to session-B, polling session-A) -> 403
    const crossSession = await registeredRoute.fetch(
      makeReq({ action: "poll", session_id: "session-A", client_id: clientId }),
      { auth: { authenticated: true, userId: "user-A", sessionId: "session-B" } },
    );
    assert.equal(crossSession.status, 403);

    // 4. Cross-owner poll (user-B polling user-A's session-A) -> 403
    const crossOwner = await registeredRoute.fetch(
      makeReq({ action: "poll", session_id: "session-A", client_id: clientId }),
      { auth: { authenticated: true, userId: "user-B", sessionId: "session-A" } },
    );
    assert.equal(crossOwner.status, 403);

    // 5. Cross-origin header -> 403
    const badOrigin = await registeredRoute.fetch(
      makeReq(
        { action: "poll", session_id: "session-A", client_id: clientId },
        { origin: "http://evil.example" },
      ),
      { auth: { authenticated: true, userId: "user-A", sessionId: "session-A" } },
    );
    assert.equal(badOrigin.status, 403);

    // 6. Cross-site sec-fetch-site -> 403
    const badFetchSite = await registeredRoute.fetch(
      makeReq(
        { action: "poll", session_id: "session-A", client_id: clientId },
        { "sec-fetch-site": "cross-site" },
      ),
      { auth: { authenticated: true, userId: "user-A", sessionId: "session-A" } },
    );
    assert.equal(badFetchSite.status, 403);

    // 7. Legitimate authenticated host context matching session_id and userId -> 200 with launcher URL
    const validAuth = { auth: { authenticated: true, userId: "user-A", sessionId: "session-A" } };
    const okPoll = await registeredRoute.fetch(
      makeReq({ action: "poll", session_id: "session-A", client_id: clientId }),
      validAuth,
    );
    assert.equal(okPoll.status, 200);
    const pollBody = await okPoll.json();
    assert.ok(pollBody.panel);
    assert.equal(pollBody.panel.session_id, "session-A");
    assert.equal("owner_id" in pollBody.panel, false);
    assert.match(pollBody.panel.url, /^http:\/\/127\.0\.0\.1:\d+\/launch\/[a-zA-Z0-9_-]{32,128}$/);

    // 8. Ack from wrong owner is rejected, valid ack consumes item
    const badAck = await registeredRoute.fetch(
      makeReq({ action: "ack", session_id: "session-A", client_id: clientId, id: pollBody.panel.id }),
      { auth: { authenticated: true, userId: "user-B", sessionId: "session-A" } },
    );
    assert.equal(badAck.status, 403);

    const okAck = await registeredRoute.fetch(
      makeReq({ action: "ack", session_id: "session-A", client_id: clientId, id: pollBody.panel.id }),
      validAuth,
    );
    assert.equal(okAck.status, 200);

    const afterAck = await registeredRoute.fetch(
      makeReq({ action: "poll", session_id: "session-A", client_id: clientId }),
      validAuth,
    );
    assert.deepEqual(await afterAck.json(), {});
  } finally {
    for (const cleanup of cleanups) cleanup?.();
    await browser.close();
    await sessions.close();
    rmSync(configDir, { recursive: true, force: true });
  }
});

// ============================================================================
// Suite 2: SEC-P1-15 — Local file transfer directory whitelist sandbox
// ============================================================================

test("SEC-P1-15: FileTransferSandbox enforces whitelist roots, symlink escape defense, and sensitive blacklist", async () => {
  const base = makeTempDir("cd-mcp-sandbox-");
  try {
    const fakeHome = join(base, "home");
    const defaultDir = join(fakeHome, "CrossDesk-Transfers");
    const allowed = join(base, "allowed");
    const outside = join(base, "outside");
    const siblingPrefix = join(base, "allowed-evil");
    const configDir = join(fakeHome, ".config", "crossdesk", "mcp");

    mkdirSync(defaultDir, { recursive: true });
    mkdirSync(join(allowed, "sub"), { recursive: true });
    mkdirSync(outside, { recursive: true });
    mkdirSync(siblingPrefix, { recursive: true });
    mkdirSync(configDir, { recursive: true });
    mkdirSync(join(fakeHome, ".ssh"), { recursive: true });
    mkdirSync(join(fakeHome, ".gnupg"), { recursive: true });
    mkdirSync(join(fakeHome, ".aws"), { recursive: true });
    mkdirSync(join(fakeHome, ".config", "autostart"), { recursive: true });
    mkdirSync(join(fakeHome, "Library", "LaunchAgents"), { recursive: true });
    mkdirSync(join(fakeHome, "Startup"), { recursive: true });
    mkdirSync(join(allowed, "dir_with_symlink"), { recursive: true });

    writeFileSync(join(defaultDir, "ok.txt"), "hello");
    writeFileSync(join(allowed, "upload.txt"), "data");
    writeFileSync(join(outside, "secret.txt"), "secret");
    writeFileSync(join(siblingPrefix, "evil.txt"), "evil");
    writeFileSync(join(configDir, "devices.json"), "{}");
    writeFileSync(join(fakeHome, ".ssh", "id_ed25519"), "key");
    writeFileSync(join(fakeHome, ".gnupg", "secring.gpg"), "gpg");
    writeFileSync(join(fakeHome, ".aws", "credentials"), "aws");
    writeFileSync(join(fakeHome, ".bashrc"), "export A=1");
    writeFileSync(join(fakeHome, ".zshrc"), "export Z=1");
    writeFileSync(join(fakeHome, ".profile"), "export P=1");
    writeFileSync(join(fakeHome, ".config", "autostart", "evil.desktop"), "[Desktop Entry]");
    writeFileSync(join(fakeHome, "Library", "LaunchAgents", "evil.plist"), "<plist/>");
    writeFileSync(join(fakeHome, "Startup", "evil.lnk"), "lnk");

    symlinkSync(join(outside, "secret.txt"), join(allowed, "link_out.txt"));
    symlinkSync(outside, join(allowed, "link_out_dir"));
    symlinkSync(join(outside, "secret.txt"), join(allowed, "dir_with_symlink", "nested_escape.txt"));

    // 1. Default root (when neither --file-root nor env is provided) allows only ~/CrossDesk-Transfers
    const defaultSandbox = new FileTransferSandbox({
      homeDir: fakeHome,
      configDir,
      env: {},
    });
    assert.ok(defaultSandbox.validateLocalPath(join(defaultDir, "ok.txt"), "upload").endsWith("ok.txt"));
    assert.throws(() => defaultSandbox.validateLocalPath(join(allowed, "upload.txt"), "upload"), {
      code: "FILE_PATH_DENIED",
    });
    assert.throws(() => defaultSandbox.validateLocalPath("/etc/passwd", "upload"), {
      code: "FILE_PATH_DENIED",
    });

    // 2. Explicit CROSSDECK_MCP_FILE_ROOTS env support & download to non-existing child
    const envSandbox = new FileTransferSandbox({
      homeDir: fakeHome,
      configDir,
      env: { CROSSDECK_MCP_FILE_ROOTS: allowed },
    });
    assert.ok(envSandbox.validateLocalPath(join(allowed, "upload.txt"), "upload").endsWith("upload.txt"));
    const pendingDest = envSandbox.validateLocalPath(join(allowed, "sub", "new_folder", "file.bin"), "download");
    assert.ok(pendingDest.endsWith(join("sub", "new_folder", "file.bin")));

    // 3. Reject sibling prefix, dotdot traversal, relative paths, and symlink escapes
    for (const [badPath, dir] of [
      [join(outside, "secret.txt"), "upload"],
      [join(siblingPrefix, "evil.txt"), "upload"],
      [join(allowed, "..", "outside", "secret.txt"), "upload"],
      ["relative/path.txt", "upload"],
      [join(allowed, "link_out.txt"), "upload"],
      [join(allowed, "link_out_dir", "drop.txt"), "download"],
      [join(allowed, "dir_with_symlink"), "upload"],
    ]) {
      assert.throws(() => envSandbox.validateLocalPath(badPath, dir), {
        code: "FILE_PATH_DENIED",
      });
    }

    // 4. Even if home directory is explicitly allowed, sensitive blacklist still blocks high-risk paths
    const homeSandbox = new FileTransferSandbox({
      allowedRoots: [fakeHome],
      homeDir: fakeHome,
      configDir,
      env: {},
    });
    for (const [sensitivePath, dir] of [
      [join(fakeHome, ".ssh", "id_ed25519"), "upload"],
      [join(fakeHome, ".gnupg", "secring.gpg"), "upload"],
      [join(fakeHome, ".aws", "credentials"), "upload"],
      [join(fakeHome, ".config", "autostart", "evil.desktop"), "download"],
      [join(fakeHome, "Library", "LaunchAgents", "evil.plist"), "download"],
      [join(fakeHome, "Startup", "evil.lnk"), "download"],
      [join(fakeHome, ".bashrc"), "upload"],
      [join(fakeHome, ".zshrc"), "download"],
      [join(fakeHome, ".profile"), "download"],
      [join(fakeHome, ".config", "fish", "config.fish"), "download"],
      [join(configDir, "devices.json"), "upload"],
    ]) {
      assert.throws(() => homeSandbox.validateLocalPath(sensitivePath, dir), {
        code: "FILE_PATH_DENIED",
      });
    }

    // 5. Filesystem root "/" cannot be configured as an allowed root
    const rootSandbox = new FileTransferSandbox({
      allowedRoots: ["/"],
      homeDir: fakeHome,
      configDir,
      env: {},
    });
    assert.equal(rootSandbox.allowedRoots.length, 0);
    assert.throws(() => rootSandbox.validateLocalPath(join(allowed, "upload.txt"), "upload"), {
      code: "FILE_PATH_DENIED",
    });

    // 6. End-to-end MCP tool call crossdesk_files_transfer rejects denied paths before touching sessions
    const store = new DeviceStore(configDir);
    await store.initialize();
    const sessions = new Sessions(store, "off", undefined, undefined, [allowed]);
    const browser = new BrowserPanel(sessions, "auto");
    const terminal = new TerminalPanel(sessions);
    const mcpServer = createServer(sessions, browser, terminal, { fileSandbox: sessions.fileSandbox });
    const linked = await createLinkedMcpClient(mcpServer);
    try {
      const deniedUpload = await linked.client.callTool({
        name: "crossdesk_files_transfer",
        arguments: {
          session_id: "sess_1",
          operation_id: "op_1",
          direction: "upload",
          paths: [join(fakeHome, ".ssh", "id_ed25519")],
          destination: "/remote/tmp",
        },
      });
      assert.equal(deniedUpload.isError, true);
      assert.equal(deniedUpload.structuredContent.error.code, "FILE_PATH_DENIED");

      const deniedDownload = await linked.client.callTool({
        name: "crossdesk_files_transfer",
        arguments: {
          session_id: "sess_1",
          operation_id: "op_2",
          direction: "download",
          paths: ["/remote/evil.desktop"],
          destination: join(fakeHome, ".config", "autostart"),
        },
      });
      assert.equal(deniedDownload.isError, true);
      assert.equal(deniedDownload.structuredContent.error.code, "FILE_PATH_DENIED");
    } finally {
      await linked.close();
      await terminal.close();
      await browser.close();
      await sessions.close();
    }
  } finally {
    rmSync(base, { recursive: true, force: true });
  }
});

// ============================================================================
// Suite 3: SEC-P2-19 — Local IPC private directory & endpoint SSRF protection
// ============================================================================

test("SEC-P2-19: BrowserPanel & TerminalPanel use 0700 private IPC directories and validate endpoints against SSRF", async () => {
  const base = makeTempDir("cd-mcp-ipc-test-");
  const configDir = join(base, "cfg");
  const fakeXdg = join(base, "xdg");
  mkdirSync(configDir, { recursive: true });
  mkdirSync(fakeXdg, { recursive: true, mode: 0o700 });
  if (process.platform !== "win32") chmodSync(fakeXdg, 0o700);

  // Start a local TCP trap server to verify SSRF payloads NEVER open a TCP connection.
  let tcpHits = 0;
  const tcpTrap = createNetServer((socket) => {
    tcpHits++;
    socket.destroy();
  });
  await new Promise((resolve) => tcpTrap.listen(0, "127.0.0.1", resolve));
  const trapPort = tcpTrap.address().port;

  try {
    // 1. Validate Windows pipe regex rules (platform simulation)
    assert.equal(
      validateIpcEndpoint("\\\\.\\pipe\\crossdesk-mcp-0123456789abcdef", "browser", { platform: "win32" }),
      "\\\\.\\pipe\\crossdesk-mcp-0123456789abcdef",
    );
    assert.equal(
      validateIpcEndpoint("\\\\.\\pipe\\crossdesk-terminal-0123456789abcdef", "terminal", { platform: "win32" }),
      "\\\\.\\pipe\\crossdesk-terminal-0123456789abcdef",
    );
    assert.equal(validateIpcEndpoint("\\\\.\\pipe\\other-service", "browser", { platform: "win32" }), undefined);
    assert.equal(validateIpcEndpoint("\\\\.\\pipe\\crossdesk-mcp-UPPER", "browser", { platform: "win32" }), undefined);
    assert.equal(validateIpcEndpoint({ host: "127.0.0.1", port: trapPort }, "browser", { platform: "win32" }), undefined);

    // 2. Reject non-string / object / out-of-prefix endpoints on POSIX
    assert.equal(validateIpcEndpoint({ host: "127.0.0.1", port: trapPort }, "browser"), undefined);
    assert.equal(validateIpcEndpoint({ host: "127.0.0.1", port: trapPort }, "terminal"), undefined);
    assert.equal(validateIpcEndpoint(12345, "browser"), undefined);
    assert.equal(validateIpcEndpoint(["/tmp/a.sock"], "browser"), undefined);
    assert.equal(validateIpcEndpoint("/tmp/cd-mcp-0123456789abcdef.sock", "browser"), undefined);

    // 3. Reject world-accessible parent directory or socket
    if (process.platform !== "win32") {
      const looseParent = join(tmpdir(), `crossdesk-mcp-ipc-loose-${process.pid}`);
      mkdirSync(looseParent, { recursive: true, mode: 0o755 });
      chmodSync(looseParent, 0o755);
      const looseSock = join(looseParent, "cd-mcp-0123456789abcdef.sock");
      const looseSrv = createNetServer();
      await new Promise((resolve) => looseSrv.listen(looseSock, resolve));
      chmodSync(looseSock, 0o600);
      try {
        assert.equal(validateIpcEndpoint(looseSock, "browser"), undefined);
      } finally {
        looseSrv.close();
        rmSync(looseParent, { recursive: true, force: true });
      }
    }

    // 4. Write malicious SSRF descriptors with object endpoints ({ host, port }) and verify zero TCP hits
    const ssrfDir = join(base, "ssrf-cfg");
    mkdirSync(ssrfDir, { recursive: true });
    writeFileSync(
      join(ssrfDir, "run-99999-malicious.json"),
      JSON.stringify({
        pid: 99999,
        endpoint: { host: "127.0.0.1", port: trapPort },
        secret: "a".repeat(32),
      }),
    );
    writeFileSync(
      join(ssrfDir, "terminal-99999-malicious.json"),
      JSON.stringify({
        endpoint: { host: "127.0.0.1", port: trapPort },
        secret: "b".repeat(32),
      }),
    );
    assert.equal(await pairBrowser(ssrfDir, "view_1234567890abcdef"), undefined);
    assert.equal(await pairBrowserLauncher(ssrfDir, "view_1234567890abcdef"), undefined);
    await assert.rejects(
      () => TerminalClient.attach(ssrfDir, "view_1234567890abcdef"),
      { code: "PANEL_NOT_FOUND" },
    );
    assert.equal(tcpHits, 0, "SSRF object endpoint must never trigger TCP connections");

    // 5. Real BrowserPanel & TerminalPanel with XDG_RUNTIME_DIR create sockets inside 0700 subdir and pair cleanly
    const xdgOpts = { env: { XDG_RUNTIME_DIR: fakeXdg } };
    const store = new DeviceStore(configDir);
    await store.initialize();
    const sessions = new Sessions(store, "auto");
    const browser = new BrowserPanel(sessions, "host", { ipcOptions: xdgOpts });
    const terminal = new TerminalPanel(sessions, xdgOpts);

    try {
      const bView = sessions.create("browser");
      const bOpen = await browser.open(bView, "deepseek-harness");
      const bootstrapUrl = await pairBrowser(configDir, bView.id, xdgOpts);
      assert.match(bootstrapUrl ?? "", /^http:\/\/127\.0\.0\.1:\d+\/#bootstrap=[a-zA-Z0-9_-]+$/);
      const launcherReply = await pairBrowserLauncher(configDir, bView.id, bOpen.browser_url, xdgOpts);
      assert.ok(launcherReply);
      assert.match(launcherReply.url, /^http:\/\/127\.0\.0\.1:\d+\/launch\/[a-zA-Z0-9_-]{32,128}$/);

      const tView = sessions.create("terminal");
      await terminal.open(tView);
      const tClient = await TerminalClient.attach(configDir, tView.id, xdgOpts);
      const ready = await tClient.call("ready", {}, 2000);
      assert.equal(ready.panel_status, "ready");

      if (process.platform !== "win32") {
        const xdgSubdir = join(fakeXdg, "crossdesk-mcp");
        assert.equal(lstatSync(xdgSubdir).mode & 0o777, 0o700);
      }
    } finally {
      await terminal.close();
      await browser.close();
      await sessions.close();
    }

    // 6. Fallback mkdtempSync 0700 directory when XDG_RUNTIME_DIR is absent
    if (process.platform !== "win32") {
      const fallbackIpc = createPrivateIpcEndpoint("browser", { env: {} });
      try {
        assert.ok(fallbackIpc.cleanupDir);
        assert.equal(lstatSync(fallbackIpc.cleanupDir).mode & 0o777, 0o700);
        assert.notEqual(dirname(fallbackIpc.endpoint), tmpdir());
      } finally {
        rmSync(fallbackIpc.cleanupDir, { recursive: true, force: true });
      }
    }
  } finally {
    tcpTrap.close();
    rmSync(base, { recursive: true, force: true });
  }
});

// ============================================================================
// Suite 4: SEC-P3-10 & SEC-P3-11 — signalingAddress & CLI npm FD forwarding
// ============================================================================

test("SEC-P3-10: signalingAddress rejects leading hyphens, consecutive dots, and invalid ports", () => {
  // Valid inputs
  assert.equal(signalingAddress("api.crossdesk.cn"), "api.crossdesk.cn");
  assert.equal(signalingAddress("api.crossdesk.cn:9099"), "api.crossdesk.cn:9099");
  assert.equal(signalingAddress("localhost"), "localhost");
  assert.equal(signalingAddress("localhost:9099"), "localhost:9099");
  assert.equal(signalingAddress("127.0.0.1"), "127.0.0.1");
  assert.equal(signalingAddress("127.0.0.1:9099"), "127.0.0.1:9099");
  assert.equal(signalingAddress("my-node-1.example.com"), "my-node-1.example.com");
  assert.equal(signalingAddress("::1"), "[::1]");
  assert.equal(signalingAddress("[::1]:9099"), "[::1]:9099");

  // Invalid inputs
  for (const bad of [
    "",
    "-leading.example.com",
    "--proxy",
    "trailing-.example.com",
    "bad.-label.com",
    "bad.label-.com",
    "a..b.com",
    "..",
    ".",
    ".example.com",
    "example.com.",
    "example.com:0",
    "example.com:09099",
    "example.com:65536",
    "[::1%eth0]",
    "not_valid_underscore.com",
  ]) {
    assert.equal(signalingAddress(bad), undefined, `expected signalingAddress(${JSON.stringify(bad)}) to be rejected`);
  }
});

test("SEC-P3-11: apps/cli/npm/cli.cjs forwards --password-fd for tunnel, bridge, and agent", () => {
  const { extractPasswordFd } = require("../../cli/npm/cli.cjs");

  assert.equal(extractPasswordFd(["tunnel", "--password-fd", "4", "-L", "2222:127.0.0.1:22", "123456789"], undefined), 4);
  assert.equal(extractPasswordFd(["tunnel", "--password-fd=7", "--stdio", "127.0.0.1:22", "123456789"], undefined), 7);
  assert.equal(extractPasswordFd(["tunnel", "-L", "2222:127.0.0.1:22", "123456789"], undefined), undefined);
  assert.equal(extractPasswordFd(["tunnel", "--", "--password-fd", "5"], undefined), undefined);
  assert.equal(extractPasswordFd(["bridge", "--stdio"], 3), 3);
  assert.equal(extractPasswordFd(["agent", "--stdio", "--password-fd=6"], 3), 6);
  assert.equal(extractPasswordFd(["tunnel", "--password-fd", "abc"], undefined), undefined);
});
