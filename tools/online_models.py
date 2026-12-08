#!/usr/bin/env python3
"""
Online language models for the AI of JARVIS OS (Kryzen OS).

When the user has switched them on (Settings > Assistant > Online model) and
the PC can reach the provider, requests go to an online model; otherwise the
built-in model on this PC (llama.cpp, jarvis_brain.LlamaServer) answers. The
online model gets exactly what the built-in one gets: the same instructions,
the same tools (every app and the whole system, through JARVIS OS), the same
voice in and out. If it fails mid-request the built-in model takes over.

Providers:
  claude   Anthropic's Claude, through the official `anthropic` SDK
           (installed in tools/online-venv: `make online-install`)
  openai   any OpenAI-compatible chat-completions service (OpenAI, OpenRouter,
           Groq, a model server on the LAN ...), by base URL

The API key belongs to the signed-in JARVIS OS account and is stored there,
encrypted (kernel/secrets.c). JARVIS OS sends it with its settings; this host
keeps it in memory only and never writes it to disk. Signing out, turning the
online model off or airplane mode sends an empty key.
~/.config/kryzen/online.json holds only tuning (e.g. {"effort": "low"}).
"""
from __future__ import annotations

import json
import os
import re
import socket
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

CONFIG = Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config")) / "kryzen" / "online.json"
ROOT = Path(__file__).resolve().parent

DEFAULT_MODEL = {"claude": "claude-opus-5-5", "openai": ""}
DEFAULT_URL = {"claude": "https://api.anthropic.com", "openai": "https://api.openai.com/v1"}


def _sdk():
    """The anthropic SDK: from the running Python, else from tools/online-venv
    (the bridge runs on the system Python, which does not have it)."""
    try:
        import anthropic
        return anthropic
    except ImportError:
        pass
    venv = ROOT / "online-venv" / "lib"
    for site in sorted(venv.glob("python3*/site-packages")):
        if str(site) not in sys.path:
            sys.path.append(str(site))
    try:
        import anthropic
        return anthropic
    except ImportError:
        return None


def load_config() -> dict:
    try:
        return json.loads(CONFIG.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def save_config(cfg: dict) -> None:
    CONFIG.parent.mkdir(parents=True, exist_ok=True)
    tmp = CONFIG.with_suffix(".tmp")
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        json.dump(cfg, f, indent=2)
    os.replace(tmp, CONFIG)
    os.chmod(CONFIG, 0o600)


def first_json(text: str) -> str:
    """The first complete {...} object in a reply (models sometimes wrap JSON
    in prose or a code fence)."""
    text = text.strip()
    if text.startswith("{"):
        try:
            json.loads(text)
            return text
        except ValueError:
            pass
    start = text.find("{")
    while start >= 0:
        depth, in_str, esc = 0, False, False
        for i in range(start, len(text)):
            c = text[i]
            if in_str:
                if esc:
                    esc = False
                elif c == "\\":
                    esc = True
                elif c == '"':
                    in_str = False
            elif c == '"':
                in_str = True
            elif c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                if depth == 0:
                    candidate = text[start:i + 1]
                    try:
                        json.loads(candidate)
                        return candidate
                    except ValueError:
                        break
        start = text.find("{", start + 1)
    return ""


class OnlineError(RuntimeError):
    """The online model could not answer: the caller uses the built-in one."""


def _split_system(messages: list) -> tuple[str, list]:
    system = "\n\n".join(m["content"] for m in messages if m["role"] == "system")
    rest = [{"role": m["role"], "content": m["content"]} for m in messages if m["role"] != "system"]
    if not rest or rest[0]["role"] != "user":
        rest.insert(0, {"role": "user", "content": "(continue)"})
    return system, rest


class ClaudeBackend:
    def __init__(self, api_key: str, model: str, effort: str):
        anthropic = _sdk()
        if anthropic is None:
            raise OnlineError("the anthropic SDK is not installed (make online-install)")
        self.anthropic = anthropic
        self.model = model or DEFAULT_MODEL["claude"]
        self.effort = effort or "low"
        # Voice requests need an answer in seconds, not minutes.
        self.client = anthropic.Anthropic(api_key=api_key, timeout=60.0, max_retries=1)
        self.name = f"{self.model} (online)"

    def complete(self, messages: list, schema: dict | None = None, max_tokens: int = 120) -> str:
        a = self.anthropic
        system, rest = _split_system(messages)
        try:
            # Server-side refusal fallback: if this model declines on safety
            # grounds, the API re-runs the request on a suitable model.
            response = self.client.beta.messages.create(
                model=self.model,
                max_tokens=16000,                     # thinking counts towards it
                system=system,
                messages=rest,
                cache_control={"type": "ephemeral"},  # the long instructions are reused every request
                output_config={"effort": self.effort},
                betas=["server-side-fallback-2026-07-01"],
                fallbacks="default",
            )
        except a.AuthenticationError as exc:
            raise OnlineError("the API key was not accepted") from exc
        except a.PermissionDeniedError as exc:
            raise OnlineError("the API key may not use this model") from exc
        except a.NotFoundError as exc:
            raise OnlineError(f"no such model: {self.model}") from exc
        except a.RateLimitError as exc:
            raise OnlineError("rate limited by the provider") from exc
        except a.BadRequestError as exc:
            raise OnlineError(f"request rejected: {exc.message}") from exc
        except a.APIStatusError as exc:
            raise OnlineError(f"provider error {exc.status_code}") from exc
        except a.APIConnectionError as exc:
            raise OnlineError("cannot reach the provider") from exc
        if response.stop_reason == "refusal":
            raise OnlineError("the online model declined this request")
        text = "".join(b.text for b in response.content if b.type == "text")
        if schema is not None:
            found = first_json(text)
            if not found:
                raise OnlineError("the online model did not answer in the expected form")
            return found
        return text


class OpenAICompatBackend:
    """Any service with an OpenAI-style /chat/completions endpoint."""

    def __init__(self, api_key: str, model: str, base_url: str):
        if not model:
            raise OnlineError("choose a model name for the OpenAI-compatible service")
        self.key = api_key
        self.model = model
        self.url = (base_url or DEFAULT_URL["openai"]).rstrip("/") + "/chat/completions"
        self.name = f"{model} (online)"

    def complete(self, messages: list, schema: dict | None = None, max_tokens: int = 120) -> str:
        body = {"model": self.model, "messages": messages, "max_tokens": max(max_tokens, 1024), "temperature": 0.1}
        if schema is not None:
            body["response_format"] = {"type": "json_object"}
        req = urllib.request.Request(self.url, json.dumps(body).encode(), method="POST",
                                     headers={"Content-Type": "application/json",
                                              "Authorization": f"Bearer {self.key}"})
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                data = json.loads(r.read().decode() or "{}")
        except urllib.error.HTTPError as exc:
            msg = {401: "the API key was not accepted", 404: f"no such model or URL ({self.model})",
                   429: "rate limited by the provider"}.get(exc.code, f"provider error {exc.code}")
            raise OnlineError(msg) from exc
        except (urllib.error.URLError, TimeoutError, OSError) as exc:
            raise OnlineError("cannot reach the provider") from exc
        try:
            text = data["choices"][0]["message"]["content"] or ""
        except (KeyError, IndexError, TypeError) as exc:
            raise OnlineError("unexpected reply from the provider") from exc
        if schema is not None:
            found = first_json(text)
            if not found:
                raise OnlineError("the online model did not answer in the expected form")
            return found
        return text


class Online:
    """Chooses whether the online model can be used right now."""

    def __init__(self, log=print):
        self.log = log
        self.enabled = False                # Settings > Assistant > Online model (and not airplane mode)
        self.prefs = {"provider": "claude", "model": "", "url": ""}
        self.key = ""                       # from JARVIS OS, memory only
        self._backend = None
        self._backend_key = None
        self._reach = (0.0, False)          # (when checked, reachable)
        self.last_error = ""
        self.lock = threading.Lock()

    # ---- settings from JARVIS OS ----
    def set_pref(self, key: str, val: str) -> None:
        with self.lock:
            if key == "online":
                self.enabled = val == "1"
            elif key == "online_provider":
                self.prefs["provider"] = "openai" if val == "openai" else "claude"
            elif key == "online_model":
                self.prefs["model"] = val.strip()
            elif key == "online_url":
                self.prefs["url"] = val.strip()
            elif key == "online_key":
                had = bool(self.key)
                self.key = val.strip()
                if bool(self.key) != had:
                    self.log(f"[online] API key for {self.prefs['provider']} "
                             f"{'received from JARVIS OS (kept in memory)' if self.key else 'cleared'}")
            self._backend = None                 # rebuilt with the new settings

    def has_key(self) -> bool:
        return bool(self.key)

    def _base_url(self) -> str:
        return self.prefs["url"] or DEFAULT_URL[self.prefs["provider"]]

    def reachable(self) -> bool:
        """A quick TCP connect to the provider, remembered for 20 s."""
        when, ok = self._reach
        if time.time() - when < 20:
            return ok
        host = urllib.parse.urlparse(self._base_url()).hostname or ""
        port = urllib.parse.urlparse(self._base_url()).port or 443
        try:
            with socket.create_connection((host, port), timeout=3):
                ok = True
        except OSError:
            ok = False
        self._reach = (time.time(), ok)
        return ok

    def backend(self):
        """The online backend to use now, or None (off, no key, offline, broken)."""
        with self.lock:
            if not self.enabled:
                return None
            key = self.key
            if not key:
                self.last_error = "no API key (add one in the AI's settings)"
                return None
            ident = (self.prefs["provider"], self.prefs["model"], self.prefs["url"], key)
            if self._backend is None or self._backend_key != ident:
                try:
                    if self.prefs["provider"] == "claude":
                        cfg = load_config()
                        self._backend = ClaudeBackend(key, self.prefs["model"], cfg.get("effort", "low"))
                    else:
                        self._backend = OpenAICompatBackend(key, self.prefs["model"], self.prefs["url"])
                    self._backend_key = ident
                except OnlineError as exc:
                    self.last_error = str(exc)
                    self._backend = None
                    return None
        if not self.reachable():
            self.last_error = "offline"
            return None
        return self._backend

    def failed(self, exc: Exception) -> None:
        """A request failed: note why, and re-check the connection next time."""
        self.last_error = str(exc)
        self._reach = (0.0, False)
        self.log(f"[online] {exc}; the built-in model takes over")

    def status(self) -> str:
        """One line for JARVIS OS (AI:CLOUD ...)."""
        if not self.enabled:
            return "off"
        b = self.backend()
        if b is not None:
            return f"ready {b.name}"
        return f"unavailable {self.last_error or 'unknown'}"
