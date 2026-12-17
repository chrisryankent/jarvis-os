#!/usr/bin/env python3
"""Source-tree operations for the Kryzen OS controller.

The controller reaches this module over the host/guest serial bridge.  Paths
are confined to this checkout; builds use a fixed set of Make targets rather
than a model-supplied shell command.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SEARCH_IGNORES = {".git", "build", "storage", "models", "__pycache__"}
WRITE_IGNORES = {".git", "build", "storage", "models"}
MAX_TEXT = 1_000_000


def _parts_blocked(path: Path, writing: bool = False) -> bool:
    parts = {part.lower() for part in path.parts}
    if parts & WRITE_IGNORES:
        return True
    if "builtin_keys.h" in parts:
        return True
    for part in path.parts:
        low = part.lower()
        if (low == ".env" or low.startswith(".env.") or low.endswith((".env", ".pem", ".p12", ".pfx"))):
            return True
    return False


def _path(value: object, *, writing: bool = False) -> Path:
    raw = str(value or "").strip()
    if not raw:
        raise ValueError("a repository-relative path is required")
    candidate = Path(raw)
    if not candidate.is_absolute():
        candidate = ROOT / candidate
    candidate = Path(os.path.abspath(candidate))
    try:
        rel = candidate.relative_to(ROOT)
    except ValueError as exc:
        raise ValueError("path is outside the Kryzen OS source tree") from exc
    if (not rel.parts and writing) or _parts_blocked(rel, writing):
        raise ValueError("that path is protected build, model, storage, or credential data")

    # Do not let an in-tree symlink redirect reads or writes elsewhere.
    cur = ROOT
    for part in rel.parts:
        cur = cur / part
        if cur.is_symlink():
            raise ValueError("symbolic links are not followed by source-tree tools")
    return candidate


def _atomic_write(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    mode = path.stat().st_mode & 0o777 if path.exists() else 0o644
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp_name, mode)
        os.replace(tmp_name, path)
    finally:
        try:
            os.unlink(tmp_name)
        except FileNotFoundError:
            pass


def _run(argv: list[str], timeout: int = 30, *, input_text: str | None = None) -> subprocess.CompletedProcess:
    env = os.environ.copy()
    for key in list(env):
        upper = key.upper()
        if any(word in upper for word in ("API_KEY", "TOKEN", "SECRET", "PASSWORD", "CREDENTIAL")):
            env.pop(key, None)
    return subprocess.run(argv, cwd=ROOT, input=input_text, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          timeout=timeout, check=False, env=env)


def _declared_make_target(target: str) -> bool:
    """Accept literal and pattern targets declared in the project Makefile."""
    try:
        lines = (ROOT / "Makefile").read_text(encoding="utf-8").splitlines()
    except OSError:
        return False
    for line in lines:
        if not line or line[0].isspace() or ":" not in line:
            continue
        left = line.split(":", 1)[0].strip()
        for token in left.split():
            if "$" in token:
                continue
            if "%" not in token and token == target:
                return True
            if "%" in token:
                pattern = "^" + ".*".join(re.escape(part) for part in token.split("%")) + "$"
                if re.fullmatch(pattern, target):
                    return True
    return False


def _tail(text: str, limit: int = 5200) -> str:
    text = text.strip()
    if len(text) <= limit:
        return text
    return "[earlier output omitted]\n" + text[-limit:]


def status(_args: dict) -> str:
    commit = _run(["git", "rev-parse", "--short", "HEAD"])
    changes = _run(["git", "status", "--short"], timeout=20)
    artifacts = []
    for label, path in (("kernel", ROOT / "kernel.elf"),
                        ("run ISO", ROOT / "build" / "jarvis-run.iso"),
                        ("software layer", ROOT / "build" / "kryzen-layers.tar")):
        if path.is_file():
            artifacts.append(f"{label}: present ({path.stat().st_size:,} bytes)")
        else:
            artifacts.append(f"{label}: missing")
    changed = changes.stdout.strip() or "clean"
    return _tail(f"Source root: {ROOT}\nCommit: {commit.stdout.strip() or 'unknown'}\n"
                 f"Working tree:\n{changed}\nBuild artifacts:\n" + "\n".join(artifacts), 4500)


def search(args: dict) -> str:
    query = str(args.get("query", "")).strip()
    if not query:
        return "error: provide text or a symbol to search for"
    base = _path(args.get("path", "."))
    if not base.exists():
        return f"error: path does not exist: {base.relative_to(ROOT)}"
    try:
        max_results = max(1, min(80, int(args.get("max_results", 30))))
    except (TypeError, ValueError):
        max_results = 30
    needle = query.casefold()
    hits: list[str] = []
    scanned = 0
    files = [base] if base.is_file() else None
    iterator = iter(files) if files is not None else (
        p for p in base.rglob("*")
        if p.is_file() and not any(part.lower() in SEARCH_IGNORES for part in p.relative_to(ROOT).parts)
    )
    for path in iterator:
        try:
            rel = path.relative_to(ROOT)
            if any(part.lower() in SEARCH_IGNORES for part in rel.parts):
                continue
            if _parts_blocked(rel, writing=False):
                continue
            if path.is_symlink() or path.stat().st_size > MAX_TEXT:
                continue
            scanned += 1
            if needle in path.name.casefold():
                hits.append(f"{rel}: [filename match]")
            try:
                with path.open("r", encoding="utf-8", errors="strict") as f:
                    for number, line in enumerate(f, 1):
                        if needle in line.casefold():
                            hits.append(f"{rel}:{number}: {line.rstrip()[:220]}")
                            if len(hits) >= max_results:
                                break
            except (UnicodeError, OSError):
                continue
            if len(hits) >= max_results:
                break
        except OSError:
            continue
    if not hits:
        return f"No source matches for {query!r} ({scanned} files scanned; generated build, model, and storage data skipped)."
    return _tail(f"Matches for {query!r} ({scanned} files scanned):\n" + "\n".join(hits), 5200)


def read(args: dict) -> str:
    path = _path(args.get("path"))
    if not path.is_file():
        return f"error: not a source file: {path.relative_to(ROOT)}"
    if path.stat().st_size > MAX_TEXT:
        return "error: file is too large for a source read"
    try:
        start = max(1, int(args.get("start_line", 1)))
        count = max(1, min(240, int(args.get("line_count", 120))))
    except (TypeError, ValueError):
        start, count = 1, 120
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except (UnicodeError, OSError) as exc:
        return f"error: cannot read source file ({exc})"
    end = min(len(lines), start - 1 + count)
    numbered = [f"{i + 1}: {lines[i]}" for i in range(start - 1, end)]
    out = f"{path.relative_to(ROOT)} lines {start}-{end} of {len(lines)}:\n" + "\n".join(numbered)
    return _tail(out, 5200)


def diagnose(args: dict) -> str:
    symptom = str(args.get("symptom", "")).strip()
    logs = str(args.get("logs", "")).strip()
    if not symptom and not logs:
        return "error: provide the symptom or relevant log output"
    evidence = []
    text = (symptom + "\n" + logs).strip()
    references = []
    for match in re.finditer(r"(?:(?:[A-Za-z]:)?[/\\\w.-]+\.(?:c|h|cpp|py|S|asm|mk|txt)):(\d+)", text):
        token = match.group(0)
        file_part, _, line_part = token.rpartition(":")
        file_part = file_part.replace("\\", "/")
        if file_part.startswith(str(ROOT) + "/"):
            file_part = file_part[len(str(ROOT)) + 1:]
        if file_part.startswith("/"):
            continue
        try:
            p = _path(file_part)
            if p.is_file():
                references.append((file_part, int(line_part)))
        except (ValueError, OSError):
            continue
    seen = set()
    for rel, line in references[:5]:
        if (rel, line) in seen:
            continue
        seen.add((rel, line))
        evidence.append(read({"path": rel, "start_line": max(1, line - 5), "line_count": 14}))
    error_lines = [ln.strip() for ln in text.splitlines()
                   if re.search(r"error|failed|failure|invalid|denied|not found|undefined reference|exception", ln, re.I)]
    terms = []
    for line in error_lines[:4]:
        cleaned = re.sub(r"[^A-Za-z0-9_ -]", " ", line)
        words = [w for w in cleaned.split() if len(w) > 3]
        if words:
            terms.append(" ".join(words[:5]))
    for term in terms[:2]:
        result = search({"query": term, "max_results": 6})
        if "No source matches" not in result:
            evidence.append(result)
    report = [f"Symptom: {symptom or '(see logs)'}"]
    if error_lines:
        report.append("Log evidence:\n" + "\n".join(error_lines[:8]))
    if evidence:
        report.append("Related source:\n" + "\n---\n".join(evidence))
    else:
        report.append("No source references or matching error strings were found automatically; use os_code_search with a distinctive symbol or error phrase.")
    return _tail("\n\n".join(report), 5200)


def edit(args: dict) -> str:
    path = _path(args.get("path"), writing=True)
    find = args.get("find")
    replacement = args.get("replace")
    if not isinstance(find, str) or not find:
        return "error: find must be a non-empty exact text block"
    if not isinstance(replacement, str):
        return "error: replace must be text (use an empty string to remove the matched text)"
    if len((find + replacement).encode("utf-8")) > 24000:
        return "error: one exact edit is limited to 24 KB; split the change into smaller edits"
    try:
        data = path.read_text(encoding="utf-8")
    except (OSError, UnicodeError) as exc:
        return f"error: cannot read {path.relative_to(ROOT)} ({exc})"
    found = data.count(find)
    try:
        expected = max(1, int(args.get("expected_count", 1)))
    except (TypeError, ValueError):
        expected = 1
    if found != expected:
        return f"error: expected {expected} exact match(es) in {path.relative_to(ROOT)}, found {found}; no change made"
    updated = data.replace(find, replacement)
    _atomic_write(path, updated.encode("utf-8"))
    return f"Updated {path.relative_to(ROOT)}: replaced {found} exact match(es)."


def write(args: dict) -> str:
    path = _path(args.get("path"), writing=True)
    content = args.get("content")
    if not isinstance(content, str):
        return "error: content must be text"
    if len(content.encode("utf-8")) > 24000:
        return "error: one source write is limited to 24 KB; split a larger file into smaller edits"
    overwrite = args.get("overwrite", False) is True
    if path.exists() and not overwrite:
        return f"error: {path.relative_to(ROOT)} already exists; set overwrite=true only if its replacement is intended"
    if path.exists() and not path.is_file():
        return "error: destination is not a regular file"
    _atomic_write(path, content.encode("utf-8"))
    return f"Wrote {path.relative_to(ROOT)} ({len(content.encode('utf-8')):,} bytes)."


def _patch_paths(diff: str) -> list[str]:
    paths = []
    for old, new in re.findall(r"^diff --git a/(.+?) b/(.+?)$", diff, re.M):
        paths.extend((old, new))
    for path in paths:
        if path == "/dev/null":
            continue
        _path(path, writing=True)
    if not paths:
        raise ValueError("patch contains no git diff file headers")
    return sorted(set(path for path in paths if path != "/dev/null"))


def patch(args: dict) -> str:
    diff = args.get("patch")
    if not isinstance(diff, str) or not diff.strip():
        return "error: provide a unified git diff"
    if len(diff.encode("utf-8")) > 24000:
        return "error: patch exceeds the 24 KB serial bridge limit; split it into smaller patches"
    try:
        paths = _patch_paths(diff)
    except ValueError as exc:
        return f"error: {exc}"
    checked = _run(["git", "apply", "--check", "--whitespace=nowarn", "-"], input_text=diff)
    if checked.returncode:
        return "error: patch check failed; no files were changed\n" + _tail(checked.stdout, 2200)
    applied = _run(["git", "apply", "--whitespace=nowarn", "-"], input_text=diff)
    if applied.returncode:
        return "error: patch application failed\n" + _tail(applied.stdout, 2200)
    return "Applied patch to: " + ", ".join(paths)


def build(args: dict) -> str:
    target = str(args.get("target", "")).strip()
    if not re.fullmatch(r"[A-Za-z0-9_./%+-]+", target):
        return "error: provide one Makefile target name"
    if target == "run" or (target.startswith("run-") and target != "run-image"):
        return "error: this target starts another emulator; build run-image and launch it after leaving the current guest"
    if not _declared_make_target(target):
        return f"error: {target!r} is not a declared target in the Kryzen OS Makefile"
    make = shutil.which("make")
    if not make:
        return "error: GNU make is unavailable on the host"
    timeout = 3600 if target == "layers" else 1200
    try:
        proc = _run([make, target], timeout=timeout)
    except subprocess.TimeoutExpired as exc:
        output = exc.stdout or ""
        if isinstance(output, bytes):
            output = output.decode("utf-8", errors="replace")
        return f"error: make {target} exceeded the {timeout // 60} minute build limit\n{_tail(output, 4500)}"
    artifact = {"kernel.elf": ROOT / "kernel.elf",
                "run-image": ROOT / "build" / "jarvis-run.iso",
                "iso": ROOT / "build" / "jarvis.iso",
                "layers": ROOT / "build" / "kryzen-layers.tar"}.get(target)
    exists = artifact.is_file() if artifact else True
    if proc.returncode:
        summary = f"error: make {target} failed with exit code {proc.returncode}."
    elif not exists:
        summary = f"error: make {target} returned success but the expected artifact is missing."
    elif artifact:
        summary = f"make {target} succeeded. Artifact: {artifact.relative_to(ROOT)} ({artifact.stat().st_size:,} bytes)."
    else:
        summary = f"make {target} succeeded."
    summary += "\nA running Kryzen session does not replace its kernel in memory; boot the new image for source changes to take effect."
    if target == "kernel.elf" and proc.returncode == 0:
        summary += " kernel.elf is compiled, but the run ISO has not been refreshed; build run-image to create the bootable image."
    if proc.stdout.strip():
        summary += "\nBuild output:\n" + _tail(proc.stdout, 4000)
    return summary


HANDLERS = {
    "os_code_status": status,
    "os_code_search": search,
    "os_code_read": read,
    "os_code_diagnose": diagnose,
    "os_code_edit": edit,
    "os_code_write": write,
    "os_code_patch": patch,
    "os_code_build": build,
}


def run(name: str, args: dict) -> str:
    handler = HANDLERS.get(name)
    if handler is None:
        return f"error: unsupported source-tree operation {name!r}"
    try:
        return handler(args if isinstance(args, dict) else {})
    except (OSError, ValueError, RuntimeError) as exc:
        return f"error: {exc}"
