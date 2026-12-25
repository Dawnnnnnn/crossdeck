export type BrowserHost = "codex" | "deepseek-harness";

// Client identity selects presentation defaults, never device authorization.
export function browserHost(info: { name?: string } | undefined): BrowserHost | undefined {
  if (info?.name === "codex-mcp-client") return "codex";
  if (info?.name === "dsh-mcp-client") return "deepseek-harness";
  return undefined;
}

export function browserNextStep(host?: BrowserHost, opened = false): string {
  const open = host === "deepseek-harness"
    ? "The CrossDesk MCP plugin for DeepSeek Harness Desktop automatically opens the panel in this session's sidebar through a private local IPC channel; no launch token is returned in tool output. Immediately check crossdesk_get_session with view_id and wait_ms=25000; do not inspect or reinstall plugins before checking panel_status. Only if panel_status remains not_confirmed, show pairing_command for the user to run locally."
    : opened
      ? "The local host process opened the CrossDesk panel directly through a private launch channel; no launch token is returned in tool output. Immediately call crossdesk_get_session with view_id and wait_ms=25000."
      : "The local host process could not open a browser automatically. Show pairing_command for the user to run locally to open the CrossDesk panel, then call crossdesk_get_session with view_id and wait_ms=25000.";
  return `${open} If the one-time launch expires, call crossdesk_open_browser with this view_id to reissue it without reconnecting the remote device.`;
}
