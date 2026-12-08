#!/usr/bin/env python3
"""
A stand-in for Ollama's OpenAI-compatible API, for testing Kryzen OS's local
model path (kernel/ai_online.c, PROV_LOCAL) and tools/ollama/setup.sh --test
without downloading a model.

It logs every request it gets (one JSON line each) and answers like a small
tool-calling model would:
  "...documents..."  -> a list_files call; after the tool result, a short text
                        answer wrapped in a <think> block the kernel must strip
  "...terminal..."   -> an open_app call for the Terminal
  "...search..."     -> a web_search call (the result must come back fenced)
  anything else      -> a plain text answer

  python3 tests/ai_local/mock_ollama.py --port 11434 --log /tmp/mock.jsonl
  python3 tests/ai_local/mock_ollama.py --reject-effort    # 400 on reasoning_effort, once

From QEMU's user network, the guest reaches it at http://10.0.2.2:<port>/v1.
"""
import argparse
import json
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ARGS = None
REJECTED = {"done": False}


def log(entry: dict) -> None:
    entry["t"] = round(time.time(), 3)
    with open(ARGS.log, "a") as f:
        f.write(json.dumps(entry) + "\n")


def tool_call(name: str, args: dict) -> dict:
    return {"id": f"call_mock{int(time.time() * 1000) % 100000}", "type": "function",
            "function": {"name": name, "arguments": json.dumps(args)}}


def answer(body: dict) -> dict:
    msgs = body.get("messages", [])
    last = msgs[-1] if msgs else {}
    if last.get("role") == "tool":
        n = last.get("content", "").count("\n")
        msg = {"role": "assistant", "content": f"<think>The tool said: {last.get('content', '')[:60]!r}. "
                                                f"Answer briefly.</think>\nYour Documents folder has {n} lines of listing."}
    else:
        text = (last.get("content") or "").lower()
        if "search" in text:
            msg = {"role": "assistant", "content": "", "tool_calls": [tool_call("web_search", {"query": "Kampala weather"})]}
        elif "document" in text:
            msg = {"role": "assistant", "content": "", "tool_calls": [tool_call("list_files", {"path": "Documents"})]}
        elif "terminal" in text:
            msg = {"role": "assistant", "content": "", "tool_calls": [tool_call("open_app", {"name": "Terminal"})]}
        else:
            msg = {"role": "assistant", "content": "Hello from the mock model."}
    return {"id": "chatcmpl-mock", "object": "chat.completion", "created": int(time.time()),
            "model": body.get("model", "?"),
            "choices": [{"index": 0, "message": msg,
                         "finish_reason": "tool_calls" if msg.get("tool_calls") else "stop"}]}


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def _send(self, code: int, obj: dict) -> None:
        data = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        log({"method": "GET", "path": self.path, "auth": self.headers.get("Authorization")})
        if self.path == "/api/version":
            return self._send(200, {"version": "0.0-mock"})
        if self.path.rstrip("/") == "/v1/models":
            return self._send(200, {"object": "list", "data": [
                {"id": "nomic-embed-text:latest", "object": "model"},
                {"id": "qwen3.5:4b", "object": "model"},
                {"id": "kryzen:latest", "object": "model"}]})
        self._send(404, {"error": {"message": "not found"}})

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n)
        try:
            body = json.loads(raw)
        except ValueError:
            log({"method": "POST", "path": self.path, "bad_json": raw[:400].decode(errors="replace")})
            return self._send(400, {"error": {"message": "invalid JSON"}})
        msgs = body.get("messages", [])
        log({"method": "POST", "path": self.path, "auth": self.headers.get("Authorization"),
             "model": body.get("model"), "tools": len(body.get("tools") or []),
             "reasoning_effort": body.get("reasoning_effort"), "roles": [m.get("role") for m in msgs],
             "system_chars": len(msgs[0].get("content", "")) if msgs and msgs[0].get("role") == "system" else 0,
             "last": msgs[-1] if msgs else None, "bytes": n})
        if self.path.rstrip("/") != "/v1/chat/completions":
            return self._send(404, {"error": {"message": "not found"}})
        if ARGS.reject_effort and "reasoning_effort" in body and not REJECTED["done"]:
            REJECTED["done"] = True
            return self._send(400, {"error": {"message": "invalid parameter: reasoning_effort is not supported"}})
        self._send(200, answer(body))

    def log_message(self, *a):
        pass


def main() -> None:
    global ARGS
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=11434)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--log", default="mock_ollama.jsonl")
    ap.add_argument("--reject-effort", action="store_true")
    ARGS = ap.parse_args()
    ThreadingHTTPServer((ARGS.host, ARGS.port), H).serve_forever()


if __name__ == "__main__":
    main()
