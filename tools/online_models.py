#!/usr/bin/env python3
"""Gemini backend for the host-side Kryzen controller.

Kryzen OS can use the same Gemini account for its in-kernel controller and
for the optional host language-model bridge. This module deliberately has one
online provider: Google Gemini's native generateContent API. Local GGUF
inference remains a separate offline fallback in jarvis_brain.py.
"""
from __future__ import annotations

import json
import base64
import socket
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

API_ROOT = "https://generativelanguage.googleapis.com/v1beta"
DEFAULT_MODEL = "gemini-3.5-flash-lite"


def first_json(text: str) -> str:
    """Return the first complete JSON object in a model reply."""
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
    """Gemini could not answer; the caller may use its local GGUF model."""


def _split_system(messages: list) -> tuple[str, list]:
    system = "\n\n".join(m["content"] for m in messages if m["role"] == "system")
    rest = [{"role": m["role"], "content": m["content"]}
            for m in messages if m["role"] != "system"]
    if not rest or rest[0]["role"] != "user":
        rest.insert(0, {"role": "user", "content": "(continue)"})
    return system, rest


class GeminiBackend:
    def __init__(self, api_key: str, model: str):
        self.key = api_key
        self.model = model if model.startswith("gemini-") else DEFAULT_MODEL
        self.url = f"{API_ROOT}/models/{urllib.parse.quote(self.model, safe='-')}:generateContent"
        self.name = f"{self.model} (Gemini)"

    def complete(self, messages: list, schema: dict | None = None,
                 max_tokens: int = 120) -> str:
        system, turns = _split_system(messages)
        contents = []
        for turn in turns:
            role = "model" if turn["role"] in ("assistant", "model") else "user"
            contents.append({"role": role, "parts": [{"text": str(turn["content"])}]})

        config = {"maxOutputTokens": max(1024, max_tokens), "temperature": 0.1}
        if schema is not None:
            config["responseMimeType"] = "application/json"
            config["responseJsonSchema"] = schema
        body = {"contents": contents, "generationConfig": config}
        if system:
            body["systemInstruction"] = {"parts": [{"text": system}]}

        request = urllib.request.Request(
            self.url, json.dumps(body).encode("utf-8"), method="POST",
            headers={"Content-Type": "application/json", "x-goog-api-key": self.key},
        )
        try:
            with urllib.request.urlopen(request, timeout=60) as response:
                data = json.loads(response.read().decode("utf-8") or "{}")
        except urllib.error.HTTPError as exc:
            try:
                detail = json.loads(exc.read().decode("utf-8") or "{}")
                message = detail.get("error", {}).get("message", "")
            except (ValueError, AttributeError):
                message = ""
            reason = message or f"Gemini returned HTTP {exc.code}"
            if exc.code == 401 or (exc.code == 400 and "api key" in reason.lower()):
                reason = "the Gemini API key was not accepted"
            elif exc.code == 429:
                reason = "Gemini rate limit or quota reached: " + reason
            raise OnlineError(reason) from exc
        except (urllib.error.URLError, TimeoutError, OSError) as exc:
            raise OnlineError("cannot reach the Gemini API") from exc

        candidates = data.get("candidates") or []
        if not candidates:
            block = data.get("promptFeedback", {}).get("blockReason")
            raise OnlineError(f"Gemini returned no answer{': ' + block if block else ''}")
        parts = candidates[0].get("content", {}).get("parts", [])
        text = "".join(part.get("text", "") for part in parts if isinstance(part, dict))
        if not text:
            raise OnlineError("Gemini returned an empty answer")
        if schema is not None:
            found = first_json(text)
            if not found:
                raise OnlineError("Gemini did not return the requested JSON")
            return found
        return text


def _interaction_media(api_key: str, model: str, prompt: str, *,
                       image: bytes | None = None, mime_type: str = "image/jpeg",
                       aspect_ratio: str = "16:9", timeout: int = 900) -> tuple[bytes, str]:
    """Run a first-party Gemini image/video generation interaction.

    Media jobs use the Interactions API because it exposes Gemini's native
    image-edit and Omni video capabilities. Results are decoded here and
    streamed to the guest filesystem by the serial bridge.
    """
    parts = [{"type": "text", "text": prompt}]
    if image is not None:
        if not image:
            raise OnlineError("the source image is empty")
        parts.append({"type": "image", "mime_type": mime_type,
                      "data": base64.b64encode(image).decode("ascii")})
    # Media files belong to the user; do not retain these interaction records
    # on Google's side after producing the requested output.
    body: dict = {"model": model, "input": parts, "store": False}
    if model == "gemini-omni-1.2-flash":
        body["response_format"] = {"type": "video", "aspect_ratio": aspect_ratio}
    request = urllib.request.Request(
        f"{API_ROOT}/interactions", json.dumps(body, separators=(",", ":")).encode("utf-8"),
        method="POST", headers={"Content-Type": "application/json",
                                "x-goog-api-key": api_key,
                                "Api-Revision": "2026-05-20"},
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            result = json.loads(response.read().decode("utf-8") or "{}")
    except urllib.error.HTTPError as exc:
        try:
            detail = json.loads(exc.read().decode("utf-8") or "{}")
            message = detail.get("error", {}).get("message", "")
        except (ValueError, AttributeError):
            message = ""
        reason = message or f"Gemini returned HTTP {exc.code}"
        if exc.code in (401, 403):
            reason = "Gemini rejected this API key or this project lacks access to the media model: " + reason
        elif exc.code == 429:
            reason = "Gemini media quota or rate limit reached: " + reason
        raise OnlineError(reason) from exc
    except (urllib.error.URLError, TimeoutError, OSError) as exc:
        raise OnlineError(f"could not reach Gemini for media generation: {exc}") from exc
    except (ValueError, UnicodeError) as exc:
        raise OnlineError("Gemini returned malformed media JSON") from exc

    expected = "video" if model == "gemini-omni-1.2-flash" else "image"
    for step in reversed(result.get("steps", [])):
        if not isinstance(step, dict) or step.get("type") != "model_output":
            continue
        for item in reversed(step.get("content", [])):
            if isinstance(item, dict) and item.get("type") == expected and item.get("data"):
                try:
                    raw = base64.b64decode(item["data"], validate=True)
                except (ValueError, TypeError) as exc:
                    raise OnlineError("Gemini returned invalid base64 media") from exc
                return raw, str(item.get("mime_type") or ("video/mp4" if expected == "video" else "image/png"))
    status = result.get("status", "completed")
    errors = result.get("errors") or []
    detail = errors[0].get("message", "") if errors and isinstance(errors[0], dict) else ""
    raise OnlineError(f"Gemini finished without returning {expected} data (status: {status})" +
                      (f": {detail}" if detail else ""))


class Online:
    """Use Gemini when enabled and reachable; local GGUF remains offline fallback."""

    def __init__(self, log=print):
        self.log = log
        self.enabled = False
        self.prefs = {"provider": "gemini", "model": DEFAULT_MODEL}
        self.key = ""
        self._backend = None
        self._backend_key = None
        self._reach = (0.0, False)
        self.last_error = ""
        self.lock = threading.Lock()

    def set_pref(self, key: str, val: str) -> None:
        with self.lock:
            if key == "online":
                self.enabled = val == "1"
            elif key == "online_provider":
                # Older OS settings may still say openai/custom/groq. Never
                # honor them: this build's only online service is Gemini.
                self.prefs["provider"] = "gemini"
            elif key == "online_model":
                self.prefs["model"] = val.strip() if val.strip().startswith("gemini-") else DEFAULT_MODEL
            elif key == "online_url":
                # Ignore saved custom endpoints so an old setting cannot send
                # prompts or credentials to another provider.
                pass
            elif key == "online_key":
                had = bool(self.key)
                self.key = val.strip()
                if bool(self.key) != had:
                    self.log(f"[online] Gemini API key {'received from Kryzen OS (kept in memory)' if self.key else 'cleared'}")
            self._backend = None

    def has_key(self) -> bool:
        return bool(self.key)

    def generate_media(self, action: str, prompt: str, *, image: bytes | None = None,
                       mime_type: str = "image/jpeg", aspect_ratio: str = "16:9") -> tuple[bytes, str]:
        """Generate/edit real Gemini media using this session's configured key."""
        with self.lock:
            enabled, key = self.enabled, self.key
        if not enabled:
            raise OnlineError("Gemini is switched off in the OS online AI settings")
        if not key:
            raise OnlineError("no Gemini API key is configured in the OS online AI settings")
        if action in ("generate_image", "edit_image"):
            return _interaction_media(key, "gemini-nano-banana-3", prompt,
                                      image=image, mime_type=mime_type)
        if action in ("generate_video", "animate_image"):
            return _interaction_media(key, "gemini-omni-1.2-flash", prompt,
                                      image=image if action == "animate_image" else None,
                                      mime_type=mime_type, aspect_ratio=aspect_ratio)
        raise OnlineError("unsupported Gemini media action")

    def reachable(self) -> bool:
        when, ok = self._reach
        if time.time() - when < 20:
            return ok
        try:
            with socket.create_connection(("generativelanguage.googleapis.com", 443), timeout=3):
                ok = True
        except OSError:
            ok = False
        self._reach = (time.time(), ok)
        return ok

    def backend(self):
        with self.lock:
            if not self.enabled:
                return None
            if not self.key:
                self.last_error = "no Gemini API key (add one in the AI settings)"
                return None
            ident = (self.prefs["model"], self.key)
            if self._backend is None or self._backend_key != ident:
                self._backend = GeminiBackend(self.key, self.prefs["model"])
                self._backend_key = ident
        if not self.reachable():
            self.last_error = "Gemini API is unreachable"
            return None
        return self._backend

    def failed(self, exc: Exception) -> None:
        self.last_error = str(exc)
        self._reach = (0.0, False)
        self.log(f"[online] Gemini failed: {exc}; the built-in local model takes over")

    def status(self) -> str:
        if not self.enabled:
            return "off"
        backend = self.backend()
        if backend is not None:
            return f"ready {backend.name}"
        return f"unavailable {self.last_error or 'unknown'}"
