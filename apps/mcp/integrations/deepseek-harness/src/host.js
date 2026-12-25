import { randomUUID, timingSafeEqual } from "node:crypto";
import { homedir } from "node:os";
import { isAbsolute, join, resolve } from "node:path";
import { requestBrowserIpc } from "../../../dist/ipc.js";

export const name = "crossdesk-sidebar";
export const inject = ["connection", "tools"];
const route = "/api/crossdesk.sidebar";

function equalText(a, b) {
  if (typeof a !== "string" || typeof b !== "string") return false;
  const left = Buffer.from(a);
  const right = Buffer.from(b);
  return left.length === right.length && timingSafeEqual(left, right);
}

function nonEmptyString(value, maxLen = 256) {
  return typeof value === "string" && value.length > 0 && value.length <= maxLen ? value : undefined;
}

function extractOwnerId(source) {
  if (!source || typeof source !== "object") return undefined;
  return (
    nonEmptyString(source.userId) ??
    nonEmptyString(source.ownerId) ??
    nonEmptyString(source.owner_id) ??
    nonEmptyString(source.subject) ??
    nonEmptyString(source.accountId) ??
    nonEmptyString(source.principal) ??
    nonEmptyString(source.user?.id) ??
    nonEmptyString(source.auth?.userId) ??
    nonEmptyString(source.auth?.subject) ??
    nonEmptyString(source.auth?.ownerId) ??
    nonEmptyString(source.auth?.accountId) ??
    nonEmptyString(source.auth?.principal)
  );
}

function collectSessionIds(target, value) {
  if (!value) return;
  if (typeof value === "string" && value.length > 0 && value.length <= 128) {
    target.add(value);
    return;
  }
  if (Array.isArray(value) || value instanceof Set) {
    for (const item of value) {
      if (typeof item === "string" && item.length > 0 && item.length <= 128) {
        target.add(item);
      }
    }
  }
}

function extractAuthContext(request, fetchCtx) {
  const sources = [
    fetchCtx?.auth,
    fetchCtx?.connection?.auth,
    fetchCtx?.connection,
    fetchCtx?.user,
    fetchCtx?.session,
    fetchCtx,
    request?.auth,
    request?.dshAuth,
    request?.user,
    request?.session,
  ].filter(Boolean);

  let authenticated;
  let ownerId;
  const boundSessionIds = new Set();

  for (const src of sources) {
    if (typeof src !== "object") continue;
    if (src.authenticated === false) authenticated = false;
    else if (src.authenticated === true && authenticated !== false) authenticated = true;
    ownerId ??= extractOwnerId(src);
    collectSessionIds(boundSessionIds, src.sessionId);
    collectSessionIds(boundSessionIds, src.session_id);
    collectSessionIds(boundSessionIds, src.session?.id);
    collectSessionIds(boundSessionIds, src.sessionIds);
    collectSessionIds(boundSessionIds, src.allowedSessions);
  }

  collectSessionIds(boundSessionIds, fetchCtx?.session?.id);
  collectSessionIds(boundSessionIds, request?.session?.id);

  // Note: `user.id` when `src` is a plain user object.
  ownerId ??= nonEmptyString(fetchCtx?.user?.id) ?? nonEmptyString(request?.user?.id);

  return { authenticated, ownerId, boundSessionIds };
}

function resolveConfigDir(config) {
  if (typeof config.configDir === "string" && isAbsolute(config.configDir)) {
    return resolve(config.configDir);
  }
  if (typeof process.env.CROSSDESK_MCP_CONFIG_DIR === "string" && process.env.CROSSDESK_MCP_CONFIG_DIR.length > 0) {
    return resolve(process.env.CROSSDESK_MCP_CONFIG_DIR);
  }
  return resolve(join(homedir(), ".config", "crossdesk", "mcp"));
}

async function lookupHostSessionOwner(ctx, sessionId) {
  try {
    const store = ctx?.sessions ?? ctx?.agent?.sessions;
    if (!store) return undefined;
    const session = typeof store.get === "function" ? await store.get(sessionId) : undefined;
    return extractOwnerId(session);
  } catch {
    return undefined;
  }
}

async function verifySessionBinding(ctx, config, request, fetchCtx, sessionId, pendingOwnerId) {
  const auth = extractAuthContext(request, fetchCtx);
  if (auth.authenticated === false) {
    return { ok: false, status: 401, code: "AUTH_REQUIRED" };
  }

  let verifiedByHook = false;
  if (typeof config.authorizeSession === "function") {
    try {
      const allowed = await config.authorizeSession(request, sessionId, fetchCtx);
      if (!allowed) return { ok: false, status: 403, code: "SESSION_FORBIDDEN" };
      verifiedByHook = true;
    } catch {
      return { ok: false, status: 403, code: "SESSION_FORBIDDEN" };
    }
  }

  const hostVerifier =
    ctx?.connection?.verifySessionAccess ??
    ctx?.sessions?.canAccess ??
    ctx?.auth?.canAccessSession;
  if (typeof hostVerifier === "function") {
    try {
      const allowed = await hostVerifier.call(ctx.connection ?? ctx.sessions ?? ctx.auth, request, sessionId, fetchCtx);
      if (!allowed) return { ok: false, status: 403, code: "SESSION_FORBIDDEN" };
      verifiedByHook = true;
    } catch {
      return { ok: false, status: 403, code: "SESSION_FORBIDDEN" };
    }
  }

  const hasAuthContext = auth.authenticated === true || auth.boundSessionIds.size > 0 || Boolean(auth.ownerId);
  if (!verifiedByHook && !hasAuthContext) {
    return { ok: false, status: 401, code: "AUTH_REQUIRED" };
  }

  if (auth.boundSessionIds.size > 0 && !auth.boundSessionIds.has(sessionId)) {
    return { ok: false, status: 403, code: "SESSION_FORBIDDEN" };
  }

  const hostSessionOwner = await lookupHostSessionOwner(ctx, sessionId);
  const requiredOwner = pendingOwnerId ?? hostSessionOwner;

  if (requiredOwner) {
    if (!auth.ownerId || !equalText(auth.ownerId, requiredOwner)) {
      return { ok: false, status: 403, code: "SESSION_OWNER_MISMATCH" };
    }
    return { ok: true };
  }

  // Without a session owner or explicit host hook, the auth context itself
  // must explicitly bind this session_id.
  if (verifiedByHook || auth.boundSessionIds.has(sessionId)) {
    return { ok: true };
  }

  return { ok: false, status: 403, code: "SESSION_BINDING_REQUIRED" };
}

// Only results from this configured MCP namespace can request navigation.
export function apply(ctx, config = {}) {
  const serverName = config.serverName ?? "crossdesk";
  if (!/^[a-zA-Z0-9_-]{1,24}$/.test(serverName)) throw new Error("Invalid CrossDesk MCP serverName");
  const configDir = resolveConfigDir(config);
  const pairLauncher =
    typeof config.pairLauncher === "function"
      ? config.pairLauncher
      : (dir, viewId, origin) => requestBrowserIpc(dir, viewId, "launcher", origin);

  const tools = new Set(["crossdesk_open", "crossdesk_connect", "crossdesk_open_browser", "crossdesk_unlock"]
    .map(tool => `mcp__${serverName}__${tool}`));
  const pending = new Map();
  let disposed = false;

  const prune = () => {
    for (const [id, item] of pending) if (item.expires_at <= Date.now()) pending.delete(id);
  };

  ctx.on("tools/result", (exec, result) => {
    if (disposed || !tools.has(exec.name) || result.isError || !exec.agent?.session?.id) return;
    const panel = result.value?.structuredContent;
    if (
      panel?.browser_host !== "deepseek-harness" ||
      panel.browser_launch !== "host" ||
      panel.browser_launch_channel !== "private_ipc" ||
      typeof panel.view_id !== "string" ||
      !/^[a-zA-Z0-9_-]{16,128}$/.test(panel.view_id) ||
      typeof panel.browser_url !== "string" ||
      !/^http:\/\/127\.0\.0\.1:\d+$/.test(panel.browser_url)
    ) {
      return;
    }

    const session = exec.agent.session.id;
    const ownerId =
      extractOwnerId(exec.agent.session) ??
      extractOwnerId(exec.agent) ??
      extractOwnerId(exec);

    void (async () => {
      let issued;
      try {
        issued = await pairLauncher(configDir, panel.view_id, panel.browser_url);
      } catch {
        return;
      }
      if (disposed || !issued || typeof issued.url !== "string") return;
      if (!/^http:\/\/127\.0\.0\.1:\d+\/launch\/[a-zA-Z0-9_-]{32,128}$/.test(issued.url)) return;
      let url;
      try {
        url = new URL(issued.url);
      } catch {
        return;
      }
      if (url.origin !== panel.browser_url || !Number.isFinite(issued.expires_at_ms)) return;
      prune();
      const expires = Math.min(issued.expires_at_ms, Date.now() + 60000);
      if (expires <= Date.now()) return;
      for (const [id, item] of pending) {
        if (item.session_id === session && item.view_id === panel.view_id) pending.delete(id);
      }
      if (pending.size >= 64) return;
      const id = randomUUID();
      pending.set(id, {
        id,
        session_id: session,
        owner_id: ownerId,
        view_id: panel.view_id,
        url: url.href,
        expires_at: expires,
        owner: undefined,
        leased_until: 0,
      });
    })();
  });

  // Connection owns authentication and the application-origin fence. Enforce
  // explicit same-origin and host auth context <-> session_id binding.
  ctx.connection.fetch.register({
    path: route,
    methods: ["POST"],
    requestBody: "buffered",
    async fetch(request, fetchCtx) {
      const reply = (value, status = 200) => Response.json(value, { status, headers: { "cache-control": "no-store" } });
      const contentType = request.headers.get("content-type")?.split(";")[0]?.trim().toLowerCase();
      if (contentType !== "application/json") return reply({ error: "CONTENT_TYPE_REQUIRED" }, 415);

      const originHeader = request.headers.get("origin");
      if (originHeader) {
        let requestOrigin;
        try {
          requestOrigin = new URL(request.url).origin;
        } catch {
          return reply({ error: "ORIGIN_DENIED" }, 403);
        }
        if (originHeader !== requestOrigin) return reply({ error: "ORIGIN_DENIED" }, 403);
      }
      const fetchSite = request.headers.get("sec-fetch-site");
      if (fetchSite && fetchSite !== "same-origin") {
        return reply({ error: "ORIGIN_DENIED" }, 403);
      }

      if (Number(request.headers.get("content-length")) > 2048) return reply({}, 413);
      let p;
      try {
        const body = await request.text();
        if (body.length > 2048) return reply({}, 413);
        p = JSON.parse(body);
      } catch {
        return reply({}, 400);
      }
      if (
        !p ||
        typeof p.session_id !== "string" ||
        p.session_id.length === 0 ||
        p.session_id.length > 128 ||
        typeof p.client_id !== "string" ||
        !/^[a-zA-Z0-9_-]{16,80}$/.test(p.client_id)
      ) {
        return reply({}, 400);
      }

      prune();

      const matchingPending = [...pending.values()].find((item) => item.session_id === p.session_id);
      const authResult = await verifySessionBinding(
        ctx,
        config,
        request,
        fetchCtx,
        p.session_id,
        matchingPending?.owner_id,
      );
      if (!authResult.ok) {
        return reply({ error: authResult.code }, authResult.status);
      }

      if (p.action === "poll") {
        const item = [...pending.values()].find(
          (candidate) =>
            candidate.session_id === p.session_id &&
            (!candidate.owner || candidate.owner === p.client_id || candidate.leased_until <= Date.now()),
        );
        if (!item) return reply({});
        item.owner = p.client_id;
        item.leased_until = Date.now() + 5000;
        const { owner, leased_until, owner_id, ...panel } = item;
        return reply({ panel });
      }
      if (p.action !== "ack" && p.action !== "release") return reply({}, 400);
      if (typeof p.id !== "string") return reply({}, 400);
      const item = pending.get(p.id);
      if (item?.session_id === p.session_id && item.owner === p.client_id) {
        if (p.action === "ack") pending.delete(p.id);
        else {
          item.owner = undefined;
          item.leased_until = 0;
        }
      }
      return reply({});
    },
  });

  ctx.effect(() => () => {
    disposed = true;
    pending.clear();
  });
}
