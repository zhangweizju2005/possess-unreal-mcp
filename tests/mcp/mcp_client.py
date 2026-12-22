"""Minimal stdlib-only MCP client helpers for the Possess native HTTP transport.

The bridge speaks JSON-RPC 2.0 over a single POST endpoint (pull-only): every
request is a plain HTTP POST to /mcp, carrying the Mcp-Session-Id returned by
initialize. No SSE stream is opened for normal requests; the server may answer
with a single `data:` line for some calls, which we tolerate.
"""

from __future__ import annotations

import json
import os
import urllib.error
import urllib.request

DEFAULT_URL = os.environ.get("MCP_URL", "http://127.0.0.1:3123/mcp")


class McpError(RuntimeError):
    pass


class McpClient:
    def __init__(self, url: str = DEFAULT_URL, timeout: float = 60.0) -> None:
        self.url = url
        self.timeout = timeout
        self.session_id: str | None = None
        self._id = 0

    def _post(self, payload: dict, *, include_session: bool = True, timeout: float | None = None):
        headers = {
            "Content-Type": "application/json",
            "Accept": "application/json, text/event-stream",
        }
        if include_session and self.session_id:
            headers["Mcp-Session-Id"] = self.session_id
        body = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(self.url, data=body, headers=headers, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=timeout or self.timeout) as resp:
                raw = resp.read().decode("utf-8", errors="replace")
                return resp.status, dict(resp.headers), raw
        except urllib.error.HTTPError as exc:
            raw = exc.read().decode("utf-8", errors="replace")
            return exc.code, dict(exc.headers), raw
        except urllib.error.URLError as exc:
            raise McpError(f"MCP endpoint unreachable at {self.url}: {exc}") from exc

    @staticmethod
    def _decode(raw: str):
        text = raw.strip()
        if text.startswith("data:") or "\ndata:" in text:
            for line in text.splitlines():
                line = line.strip()
                if line.startswith("data:"):
                    text = line[len("data:"):].strip()
                    break
        return json.loads(text) if text else None

    def initialize(self, client_name: str = "possess-python-test", protocol: str = "2025-06-18") -> dict:
        self._id += 1
        status, headers, raw = self._post(
            {
                "jsonrpc": "2.0",
                "id": self._id,
                "method": "initialize",
                "params": {
                    "protocolVersion": protocol,
                    "capabilities": {},
                    "clientInfo": {"name": client_name, "version": "1.0"},
                },
            },
            include_session=False,
        )
        if status != 200:
            raise McpError(f"initialize failed: HTTP {status}: {raw[:300]}")
        sid = None
        for k, v in headers.items():
            if k.lower() == "mcp-session-id":
                sid = v
                break
        if not sid:
            raise McpError("initialize returned no Mcp-Session-Id header")
        self.session_id = sid
        # notifications/initialized is fire-and-forget; some servers return 202.
        self._post({"jsonrpc": "2.0", "method": "notifications/initialized"})
        return self._decode(raw) or {}

    def request(self, method: str, params: dict | None = None, timeout: float | None = None) -> dict:
        self._id += 1
        payload = {"jsonrpc": "2.0", "id": self._id, "method": method}
        if params is not None:
            payload["params"] = params
        status, _headers, raw = self._post(payload, timeout=timeout)
        if status != 200:
            raise McpError(f"{method} failed: HTTP {status}: {raw[:500]}")
        data = self._decode(raw)
        if isinstance(data, dict) and "error" in data:
            raise McpError(f"{method} returned JSON-RPC error: {data['error']}")
        return data or {}

    def list_tools(self) -> list[dict]:
        data = self.request("tools/list")
        return data.get("result", {}).get("tools", [])

    def call_tool(self, name: str, arguments: dict | None = None, timeout: float | None = None) -> dict:
        data = self.request(
            "tools/call",
            {"name": name, "arguments": arguments or {}},
            timeout=timeout,
        )
        return data.get("result", {})


def parse_tool_payload(result: dict) -> object:
    """Extract the handler's JSON payload from an MCP tools/call result.

    The bridge returns content[0].text as "<message>\\n\\n<json>" (or plain text)
    plus structuredContent. Prefer structuredContent, fall back to the text body.
    """
    structured = result.get("structuredContent")
    if isinstance(structured, dict):
        return structured
    for item in result.get("content", []) or []:
        if item.get("type") == "text":
            text = item.get("text", "")
            marker = text.find("\n\n")
            body = text[marker + 2:] if marker >= 0 else text
            try:
                return json.loads(body)
            except json.JSONDecodeError:
                return text
    return None
