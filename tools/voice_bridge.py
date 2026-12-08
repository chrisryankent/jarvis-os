#!/usr/bin/env python3
"""
Host microphone bridge for JARVIS OS.

QEMU exposes COM2 as a Unix socket. This script connects to that socket and
sends lines in the form `VOICE:<transcript>`. The guest treats those lines as
microphone transcripts, separate from the COM1 debug terminal.

The AI is opt-in on the guest (Settings > Assistant). The guest tells this
bridge what is wanted with PREF lines, and nothing more runs than that:
  PREF:ai=0/1            the language model is loaded only while 1
  PREF:listen=0/1        voice commands on the desktop
  PREF:signin_voice=0/1  a spoken passphrase on the sign-in screen
  PREF:name=<name>       the name the user gave the AI: the wake word
  PREF:voice=male/female the voice it speaks with
  PREF:online=0/1, online_provider, online_model, online_url, online_key
                         the online model (tools/online_models.py); the key is
                         stored in JARVIS OS, held here in memory only, never printed
With nothing to listen for, the microphone is closed (no pw-record running).
"""

from __future__ import annotations

import argparse
import hashlib
import http.client
import uuid
import array
import collections
import json
import math
import os
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import wave
from pathlib import Path

# Ways whisper writes "Jarvis", used only if the user named the AI that.
JARVIS_SPELLINGS = ("javis", "jervis", "gavis", "travis", "jarvas", "jarves")
FOLLOW_UP_SECONDS = 20.0              # after the AI speaks, answer without the wake word
LOCKED = [True]                       # sign-in screen up (PREF:locked from JARVIS OS)
# What the guest wants (PREF lines). Until it says, nothing is on.
AI_ON = [False]
LISTEN = [False]
SIGNIN_VOICE = [False]
AI_NAME = [""]                        # the name the user gave the AI ("" = none yet)
VOICE_GENDER = ["male"]


def mic_wanted() -> bool:
    """The microphone is needed for a spoken passphrase (sign-in screen) or
    for voice commands (desktop, AI on); otherwise it stays closed."""
    if LOCKED[0]:
        return SIGNIN_VOICE[0]
    return AI_ON[0] and LISTEN[0]


def wake_words() -> tuple[str, ...]:
    name = AI_NAME[0].strip().lower()
    if not name:
        return ()
    words = (name, f"hey {name}", f"ok {name}", f"okay {name}")
    if name == "jarvis":
        words += JARVIS_SPELLINGS
    return words
LAST_REPLY_END = [0.0]
# Only a real answer opens the follow-up window. "Sorry, I didn't catch that"
# and similar opened it too, so a TV playing nearby kept it open for ever:
# its dialogue got an apology, the apology reopened the window, and so on.
FOLLOW_UP_OPEN = [False]
NON_ANSWERS = ("sorry, i didn't catch that", "my language model is still starting",
               "that didn't match", "please say your passphrase", "voice sign-in is paused")


def opens_follow_up(said: str) -> bool:
    s = said.strip().lower()
    return not any(s.startswith(p) for p in NON_ANSWERS)
NOISE_TERMS = (
    "music",
    "dramatic",
    "suspenseful",
    "applause",
    "laughter",
    "laughing",
    "chattering",
    "people chattering",
    "indistinct chatter",
    "foreign language",
    "car engine",
    "engine revving",
    "background noise",
    "silence",
    "inaudible",
    "blank audio",
)
# Phrases whisper invents for silence or faint noise.
HALLUCINATIONS = (
    "thank you", "thanks for watching", "thank you for watching", "you", "bye",
    "so", "okay", "the end", "i m sorry", "thanks",
)
VOICE_PROFILE = Path(__file__).resolve().parent / "voice" / "profile.json"

# Half-duplex state shared between the speaking and listening threads: while
# JARVIS is talking (and for a moment after) the microphone is ignored, and
# anything transcribed that matches what was just said is dropped. Without
# this the bridge heard JARVIS's own voice and answered it, forever.
VOICE_VOLUME = [1.0]                  # Settings > System > Sound (JARVIS voice)
SEND_LOCK = threading.Lock()          # the brain and the bridge share the socket
BRAIN = None                          # (GuestLink, ask queue, ...) when the language model runs
ONLINE = None                         # online_models.Online: settings for the online model
SPEAKING = threading.Event()
SPOKEN_LOCK = threading.Lock()
RECENT_SPOKEN: collections.deque = collections.deque(maxlen=6)   # (time, normalized text)
LAST_SPEECH_END = [0.0]

SELF_AUDIO_TERMS = (
    "say a command",
    "what would you like to do",
)


def connect_socket(path: str, retries: int = 120) -> socket.socket:
    last_error: OSError | None = None
    for _ in range(retries):
        try:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.connect(path)
            return sock
        except OSError as exc:
            last_error = exc
            time.sleep(0.25)
    raise SystemExit(f"[bridge] Could not connect to {path}: {last_error}")


def send_voice(sock: socket.socket, text: str) -> None:
    text = " ".join(text.strip().split())
    if not text:
        return
    try:
        with SEND_LOCK:
            sock.sendall(f"VOICE:{text}\n".encode("utf-8"))
        try:
            print(f"[bridge] sent: {text}", flush=True)
        except (BlockingIOError, BrokenPipeError):
            pass
    except (BrokenPipeError, OSError):
        pass


def send_ready(sock: socket.socket, verbose: bool = True) -> None:
    with SEND_LOCK:
        sock.sendall(b"BRIDGE:READY\n")
    if verbose:
        print("[bridge] guest handshake sent", flush=True)


def load_voice_profile() -> dict:
    """tools/voice/profile.json, written by tools/record_voice.py."""
    try:
        return json.loads(VOICE_PROFILE.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def host_tts_available() -> bool:
    return bool(load_voice_profile().get("tts_cmd")) or shutil.which("spd-say") is not None


def phrase_key(text: str) -> str:
    """Cache file name for a sentence: shared with voice_engine.py --render."""
    return hashlib.sha1(normalize_text(text).encode()).hexdigest()[:16]


FEMALE_VOICE = "bf_emma"              # Kokoro voice for "female" (same accent as bm_george)


def profile_live_voice(profile: dict) -> str:
    """The male live voice configured in profile.json (default bm_george)."""
    cmd = profile.get("tts_cmd") or []
    if "--voice" in cmd and cmd.index("--voice") + 1 < len(cmd):
        return cmd[cmd.index("--voice") + 1]
    return "bm_george"


def current_voice(profile: dict) -> str:
    return FEMALE_VOICE if VOICE_GENDER[0] == "female" else profile_live_voice(profile)


def with_voice(cmd: list[str], voice: str) -> list[str]:
    """The voice engine command with the chosen voice in place of the one
    written in profile.json."""
    cmd = list(cmd)
    if "--voice" in cmd and cmd.index("--voice") + 1 < len(cmd):
        cmd[cmd.index("--voice") + 1] = voice
    return cmd


def cache_dirs(profile: dict) -> list[str]:
    """Pre-recorded sentences for the chosen voice. Male: your own cloned
    voice first (cache_dir, `make voice-render`), then the live male voice
    (live_cache_dir). Female: only its own folder (cache-live-bf_emma)."""
    if VOICE_GENDER[0] == "female":
        live = profile.get("live_cache_dir")
        return [str(Path(live).parent / f"cache-live-{FEMALE_VOICE}")] if live else []
    return [d for d in (profile.get("cache_dir"), profile.get("live_cache_dir")) if d]


def cached_phrase(text: str, profile: dict) -> Path | None:
    """A pre-recorded clip of exactly this sentence, in the chosen voice."""
    for cache in cache_dirs(profile):
        path = Path(cache) / f"{phrase_key(text)}.wav"
        if path.exists():
            return path
    return None


RENDERING = [False]


def prerecord_voice(profile: dict) -> None:
    """First time the female voice is chosen: record the fixed sentences
    (voice_phrases.txt) in it, in the background at low priority, so they
    then play instantly as they do for the male voice."""
    if RENDERING[0] or VOICE_GENDER[0] != "female":
        return
    dirs = cache_dirs(profile)
    cmd = profile.get("tts_cmd") or []
    if not dirs or not any("kokoro_server.py" in c for c in cmd):
        return
    if Path(dirs[0]).is_dir() and any(Path(dirs[0]).glob("*.wav")):
        return
    phrases = Path(__file__).resolve().parent / "voice_phrases.txt"
    if not phrases.exists():
        return
    RENDERING[0] = True
    print(f"[bridge] recording the fixed sentences in the {FEMALE_VOICE} voice (background)", flush=True)
    subprocess.Popen(["nice", "-n", "15", cmd[0], cmd[1], "--render", str(phrases), "--voice", FEMALE_VOICE],
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL,
                     start_new_session=True)


def split_sentences(text: str) -> list[str]:
    parts = re.split(r"(?<=[.!?])\s+", text.strip())
    return [p for p in parts if p]


def synthesize(text: str, profile: dict, out: Path) -> bool:
    """Run the configured voice engine (profile.json "tts_cmd"); it writes a WAV."""
    template = profile.get("tts_cmd")
    if not template:
        return False
    values = {
        "text": text,
        "out": str(out),
        "ref": str(profile.get("reference_wav", "")),
        "ref_text": str(profile.get("reference_text", "")),
    }
    try:
        cmd = [part.format(**values) for part in with_voice(template, current_voice(profile))]
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=300)
    except (OSError, subprocess.SubprocessError, KeyError, IndexError) as exc:
        print(f"[bridge] voice engine failed ({exc}); using system voice", flush=True)
        return False
    return out.exists()


KOKORO_SOCKET = f"/tmp/jarvis-kokoro-{os.getuid()}.sock"
LAST_WARM = [0.0]


def live_voice_ready(profile: dict) -> bool:
    """False while the Kokoro voice is still loading (its socket appears once
    the model is in memory, ~15-30 s after start). Callers then speak with the
    system voice at once instead of waiting for it on every sentence. If it
    is not running at all it is started again in the background."""
    if not any("kokoro_server.py" in part for part in profile.get("tts_cmd") or []):
        return True                                  # another engine: no way to tell, just try it
    if os.path.exists(KOKORO_SOCKET):
        return True
    warm = profile.get("warm_cmd")
    if warm:
        warm = with_voice(warm, current_voice(profile))
    if warm and time.time() - LAST_WARM[0] > 60:     # one start at a time (it also holds a lock)
        LAST_WARM[0] = time.time()
        subprocess.Popen(warm, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         stdin=subprocess.DEVNULL, start_new_session=True)
    return False


def system_say(text: str) -> bool:
    if not shutil.which("spd-say"):
        return False
    # -w: block until finished, so SPEAKING covers the whole utterance.
    subprocess.run(["spd-say", "-w", "-r", "-15", "-t", "female1" if VOICE_GENDER[0] == "female" else "male1", text],
                   check=False)
    return True


def speak_with_profile(text: str, profile: dict) -> bool:
    """Speak through the voice engine, one sentence at a time: the next
    sentence is synthesised while the current one plays, so a long reply
    starts after the first sentence instead of after the whole text.
    Pre-recorded sentences play at once; a sentence the engine cannot make
    (still loading, or it failed) is said with the system voice, and the
    rest of the reply still follows. Returns False only if there is no
    voice engine or player at all (caller falls back)."""
    if not profile.get("tts_cmd") or not shutil.which("pw-play"):
        return False
    sentences = split_sentences(text) or [text]
    with tempfile.TemporaryDirectory(prefix="jarvis-tts-") as tmp:
        clips: list[Path | None] = [None] * len(sentences)
        ready = [threading.Event() for _ in sentences]

        def produce() -> None:
            for i, sentence in enumerate(sentences):
                cached = cached_phrase(sentence, profile)
                if cached:
                    clips[i] = cached
                elif live_voice_ready(profile):
                    out = Path(tmp) / f"s{i}.wav"
                    clips[i] = out if synthesize(sentence, profile, out) else None
                ready[i].set()

        worker = threading.Thread(target=produce, daemon=True)
        worker.start()
        spoke = False
        for i, sentence in enumerate(sentences):
            ready[i].wait()
            if clips[i] is not None:
                subprocess.run(["pw-play", "--volume", f"{VOICE_VOLUME[0]:.2f}", str(clips[i])], check=False)
                spoke = True
            elif system_say(sentence):
                spoke = True
        worker.join(timeout=1)
        return spoke


def speak_host(text: str, wait: bool = True) -> None:
    text = " ".join(text.strip().split())
    if not text:
        return

    with SPOKEN_LOCK:
        RECENT_SPOKEN.append((time.time(), normalize_text(text)))
    SPEAKING.set()
    try:
        profile = load_voice_profile()
        cached = cached_phrase(text, profile)
        if cached and shutil.which("pw-play"):
            subprocess.run(["pw-play", "--volume", f"{VOICE_VOLUME[0]:.2f}", str(cached)], check=False)
            return
        if speak_with_profile(text, profile):
            return
        if system_say(text):
            return
        print(f"[bridge] host TTS unavailable, would say: {text}", flush=True)
    finally:
        LAST_SPEECH_END[0] = time.time()
        SPEAKING.clear()


def is_echo_of_speech(text: str, window: float = 20.0) -> bool:
    """True if the transcript is (mostly) something JARVIS itself just said."""
    words = normalize_text(text).split()
    if not words:
        return False
    now = time.time()
    with SPOKEN_LOCK:
        # a long reply (or a slow transcription) can outlast the window
        # measured from when it started: count from when speaking ended too
        recent = [spoken for when, spoken in RECENT_SPOKEN
                  if now - when <= window or now - LAST_SPEECH_END[0] <= 12.0]
    stop = {"the", "a", "an", "to", "is", "i", "im", "you", "it", "and", "of", "what", "get", "go", "now", "this", "that"}
    for spoken in recent:
        spoken_words = set(spoken.split())
        hits = sum(1 for w in words if w in spoken_words)
        if hits / len(words) >= 0.6:
            return True
        # short phrases: any meaningful word JARVIS just said is enough ("Get ready." after "I'm ready")
        content = [w for w in words if w not in stop]
        if len(words) <= 3 and content and any(w in spoken_words for w in content):
            return True
    return False


def guest_reader(sock: socket.socket, args: argparse.Namespace, stop: threading.Event) -> None:
    buf = ""
    while not stop.is_set():
        try:
            ready, _, _ = select.select([sock], [], [], 0.25)
            if not ready:
                continue
            data = sock.recv(1024)
            if not data:
                return
        except OSError:
            return

        buf += data.decode("utf-8", errors="ignore")
        while "\n" in buf:
            line, buf = buf.split("\n", 1)
            line = line.strip()
            if not line:
                continue
            if line.startswith("ASK:") and BRAIN:
                text = line[4:].strip().replace("\\n", " ")
                print(f"[bridge] asking the brain: {text}", flush=True)
                BRAIN[1].put(text)
                continue
            if line.startswith("RESULT:") and BRAIN:
                BRAIN[0].deliver(line)
                continue
            if line.startswith("PREF:"):
                key, _, val = line[5:].strip().partition("=")
                if key.startswith("online") and ONLINE is not None:
                    ONLINE.set_pref(key, val)
                    shown = "(hidden)" if key == "online_key" else val
                    print(f"[bridge] setting from JARVIS OS: {key}={shown}", flush=True)
                    continue
                if key == "volume":
                    VOICE_VOLUME[0] = max(0, min(100, int(val or 100))) / 100.0
                elif key == "web" and BRAIN:
                    BRAIN[2]["web"] = val == "1"
                elif key == "forget" and BRAIN:
                    BRAIN[2]["forget"] = True
                elif key == "locked":
                    LOCKED[0] = val == "1"
                    if not LOCKED[0]:
                        LAST_REPLY_END[0] = time.time()     # just signed in: listen for a first command
                        FOLLOW_UP_OPEN[0] = True
                elif key == "name":
                    AI_NAME[0] = val.strip()
                    if BRAIN:
                        BRAIN[2]["name"] = AI_NAME[0] or "the assistant"
                elif key == "voice":
                    VOICE_GENDER[0] = "female" if val == "female" else "male"
                    if AI_ON[0]:
                        prerecord_voice(load_voice_profile())
                elif key == "listen":
                    LISTEN[0] = val == "1"
                elif key == "signin_voice":
                    SIGNIN_VOICE[0] = val == "1"
                elif key == "ai":
                    set_ai(sock, args, val == "1")
                print(f"[bridge] setting from JARVIS OS: {line[5:].strip()}", flush=True)
                continue
            if line.startswith("SAY:"):
                text = line[4:].strip()
                try:
                    print(f"[bridge] host speaking: {text}", flush=True)
                except (BlockingIOError, BrokenPipeError):
                    pass
                if not args.no_host_tts:
                    speak_host(text, wait=not args.async_host_tts)
                LAST_REPLY_END[0] = time.time()
                FOLLOW_UP_OPEN[0] = opens_follow_up(text)
            else:
                try:
                    print(f"[bridge] guest: {line}", flush=True)
                except (BlockingIOError, BrokenPipeError):
                    pass


def set_ai(sock: socket.socket, args: argparse.Namespace, on: bool) -> None:
    """The user switched the AI on or off (or signed in as someone who has
    it on or off). On: load the language model and the live voice. Off: stop
    the model, so it uses no memory or CPU."""
    global BRAIN
    if on == AI_ON[0]:
        return
    AI_ON[0] = on
    if on:
        print(f"[bridge] the AI is on ({AI_NAME[0] or 'unnamed'}): starting it", flush=True)
        if not args.no_host_tts:
            profile = load_voice_profile()
            warm = profile.get("warm_cmd")
            if warm:
                subprocess.Popen(with_voice(warm, current_voice(profile)), stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL, start_new_session=True)
            prerecord_voice(profile)
        if not args.no_brain and BRAIN is None:
            try:
                sys.path.insert(0, str(Path(__file__).resolve().parent))
                import jarvis_brain
                BRAIN = jarvis_brain.start_for_bridge(sock, SEND_LOCK, args.brain_model, ONLINE)
                if BRAIN:
                    BRAIN[2]["name"] = AI_NAME[0] or "the assistant"
            except Exception as exc:
                print(f"[bridge] brain not started: {exc}", flush=True)
    else:
        print("[bridge] the AI is off: the language model is stopped", flush=True)
        if BRAIN:
            try:
                import jarvis_brain
                jarvis_brain.stop_brain(BRAIN)
            except Exception as exc:
                print(f"[bridge] stopping the brain: {exc}", flush=True)
            BRAIN = None


def ready_announcer(sock: socket.socket, args: argparse.Namespace, stop: threading.Event) -> None:
    deadline = time.time() + args.ready_repeat
    first = True
    while not stop.is_set() and time.time() < deadline:
        try:
            send_ready(sock, verbose=first)
            first = False
        except OSError:
            return
        time.sleep(0.5)


def find_whisper_cli(explicit: str | None) -> str | None:
    if explicit:
        return explicit
    for candidate in (
        "whisper-cli",
        "whisper.cpp",
        "main",
        "tools/vendor/whisper.cpp/build/bin/whisper-cli",
        "tools/vendor/whisper.cpp/build/bin/main",
    ):
        path = shutil.which(candidate) or (candidate if Path(candidate).exists() else None)
        if path:
            return path
    return None


# Measured on a 4-core laptop CPU (i5-8250U), model kept loaded:
#   base.en  ~2 s per sentence, exact on commands
#   medium.en ~55 s per sentence (too slow for conversation)
MODEL_PREFERENCE = ("ggml-base.en.bin", "ggml-small.en.bin", "ggml-medium.en.bin")


def pick_model(explicit: str | None) -> str | None:
    """The given model, or the best installed one for live use (fastest
    first: on a laptop CPU only base.en answers quickly enough to talk to)."""
    if explicit:
        return explicit
    stt = Path(__file__).resolve().parent / "models" / "stt"
    for name in MODEL_PREFERENCE:
        if (stt / name).exists():
            return str(stt / name)
    return None


class WhisperServer:
    """whisper.cpp's server, started once and kept running, so the model is
    loaded a single time instead of once per sentence."""

    def __init__(self, exe: str, model: str, threads: int):
        self.port = 8178
        self.proc = None
        if self._alive():                       # one left running by an earlier session: use it
            return
        log = open(Path(tempfile.gettempdir()) / "jarvis-whisper.log", "ab")
        self.proc = subprocess.Popen(
            [exe, "-m", model, "-t", str(threads), "--host", "127.0.0.1", "--port", str(self.port),
             "-l", "en", "-nf", "-sns", "--prompt", WHISPER_PROMPT],
            stdout=log, stderr=log, stdin=subprocess.DEVNULL)
        deadline = time.time() + 180
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError("whisper-server exited (port in use, or bad model?)")
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=1):
                    return
            except OSError:
                time.sleep(0.5)
        raise RuntimeError("whisper-server did not start")

    def _alive(self) -> bool:
        try:
            conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=2)
            conn.request("GET", "/")
            ok = conn.getresponse().status < 500
            conn.close()
            return ok
        except OSError:
            return False

    def transcribe(self, wav: Path) -> str:
        """Text of the confident segments only: whisper invents words for
        noise, and says so in no_speech_prob / avg_logprob."""
        boundary = uuid.uuid4().hex
        fields = {"response_format": "verbose_json", "temperature": "0.0", "prompt": whisper_prompt()}
        body = b""
        for name, value in fields.items():
            body += (f"--{boundary}\r\nContent-Disposition: form-data; name=\"{name}\"\r\n\r\n"
                     f"{value}\r\n").encode()
        body += (f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.wav\"\r\n"
                 f"Content-Type: audio/wav\r\n\r\n").encode() + wav.read_bytes() + f"\r\n--{boundary}--\r\n".encode()
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=300)
        try:
            conn.request("POST", "/inference", body, {"Content-Type": f"multipart/form-data; boundary={boundary}"})
            resp = conn.getresponse()
            body = resp.read().decode("utf-8", errors="ignore")
        finally:
            conn.close()
        if resp.status != 200:
            return ""
        try:
            data = json.loads(body)
        except ValueError:
            return body.strip()
        kept, dropped = [], []
        for seg in data.get("segments") or []:
            text = (seg.get("text") or "").strip()
            if seg.get("no_speech_prob", 0.0) > NO_SPEECH_MAX or seg.get("avg_logprob", 0.0) < LOGPROB_MIN:
                dropped.append(text)
            else:
                kept.append(text)
        if dropped and not LOCKED[0]:
            try:
                print(f"[bridge] unsure, not used: {' '.join(dropped)!r}", flush=True)
            except (BlockingIOError, OSError):
                pass
        self.last_unsure = " ".join(dropped).strip()
        if not data.get("segments"):
            return (data.get("text") or "").strip()
        return " ".join(kept).strip()

    last_unsure = ""

    def close(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()


def normalize_text(text: str) -> str:
    text = text.lower().replace("'", "")
    text = re.sub(r"[^a-z0-9]+", " ", text)
    return " ".join(text.split())


def clean_transcript(text: str) -> str:
    text = re.sub(r"\[[^\]]*\]", " ", text)
    return " ".join(text.strip().split())


def is_repetition(text: str) -> bool:
    """Whisper's tell-tale invention on noise or music: the same words over
    and over ("The next one is the next one.", "X. X.")."""
    words = normalize_text(text).split()
    if len(words) < 6:
        return False
    half = len(words) // 2
    if words[:half] == words[half:half * 2]:
        return True
    return len(set(words)) / len(words) < 0.45


def is_noise_or_self_audio(text: str) -> bool:
    normalized = normalize_text(text)
    if not normalized:
        return True
    if is_repetition(text):
        return True

    if any(term in normalized for term in SELF_AUDIO_TERMS):
        return True
    if normalized in HALLUCINATIONS or normalized.startswith("i heard"):
        return True
    if is_echo_of_speech(text):
        return True

    bracketed = text.strip().startswith(("(", "[")) and text.strip().endswith((")", "]"))
    if bracketed and any(term in normalized for term in NOISE_TERMS):
        return True

    words = normalized.split()
    if len(words) <= 4 and any(term in normalized for term in NOISE_TERMS):
        return True

    return False


def wake_command(text: str, wake_words: tuple[str, ...]) -> tuple[bool, str]:
    """(woke, command): the wake word within the first three words, and the
    words after it exactly as said (capitals and punctuation kept, so
    "Jarvis, type Hello World." types "Hello World.")."""
    tokens = list(re.finditer(r"[A-Za-z0-9']+", text))
    if not tokens:
        return False, ""
    words = [normalize_text(t.group()) for t in tokens]
    wake_tokens = sorted((normalize_text(w).split() for w in wake_words), key=len, reverse=True)
    for index in range(0, min(len(words), 3)):
        for wt in wake_tokens:
            if wt and words[index:index + len(wt)] == wt:
                end = tokens[index + len(wt) - 1].end()
                command = text[end:].lstrip(" ,.!?:;-")
                return True, command.strip()
    # A name of the user's choosing may be one whisper spells a little
    # differently ("Zara" / "Sara"): a close match of the whole name counts,
    # for names of 4 letters or more (shorter ones would match everyday words).
    name = normalize_text(AI_NAME[0]).split()
    if name and len("".join(name)) >= 4:
        import difflib
        for index in range(0, min(len(words), 3)):
            said = words[index:index + len(name)]
            if len(said) == len(name) and difflib.SequenceMatcher(None, " ".join(said), " ".join(name)).ratio() >= 0.75:
                end = tokens[index + len(name) - 1].end()
                return True, text[end:].lstrip(" ,.!?:;-").strip()
    return False, ""


FRAME_MS = 30
FRAME_SAMPLES = 16000 * FRAME_MS // 1000
FRAME_BYTES = FRAME_SAMPLES * 2


def frame_rms(frame: bytes) -> float:
    samples = array.array("h")
    samples.frombytes(frame)
    if not samples:
        return 0.0
    return math.sqrt(sum(v * v for v in samples) / len(samples))


def listen_utterances(target: str | None, max_seconds: float, active=lambda: True):
    """Yield one complete spoken utterance at a time as 16 kHz mono PCM.

    The microphone is read continuously and cut where the speaker pauses,
    instead of in fixed 4-second blocks that chopped sentences in half and
    sent pure silence to whisper (which then invented text for it).
    """
    cmd = ["pw-record", "--rate", "16000", "--channels", "1", "--format", "s16", "--raw", "-"]
    if target:
        cmd[1:1] = ["--target", target]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)

    noise = 150.0                                   # running background level
    preroll: collections.deque = collections.deque(maxlen=10)   # 0.3 s before speech
    voiced: list[bytes] = []
    loud_run = 0
    quiet_run = 0
    in_speech = False
    end_quiet = int(800 / FRAME_MS)                 # 0.8 s pause ends an utterance
    max_frames = int(max_seconds * 1000 / FRAME_MS)

    try:
        while True:
            if not active():                        # nothing to listen for: close the microphone
                return
            frame = proc.stdout.read(FRAME_BYTES)
            if len(frame) < FRAME_BYTES:
                return

            # Deaf while JARVIS is speaking, and briefly after (room echo).
            if SPEAKING.is_set() or time.time() - LAST_SPEECH_END[0] < 1.5:
                voiced.clear(); preroll.clear()
                in_speech = False; loud_run = quiet_run = 0
                continue

            level = frame_rms(frame)
            threshold = max(350.0, noise * 3.0)
            loud = level > threshold

            if not in_speech:
                preroll.append(frame)
                if loud:
                    loud_run += 1
                else:
                    loud_run = 0
                    noise = noise * 0.95 + level * 0.05
                if loud_run >= 4:                   # 120 ms of sound = speech started
                    in_speech = True
                    voiced = list(preroll)
                    quiet_run = 0
                continue

            voiced.append(frame)
            quiet_run = 0 if loud else quiet_run + 1
            if quiet_run >= end_quiet or len(voiced) >= max_frames:
                speech_frames = len(voiced) - quiet_run
                pcm = b"".join(voiced)
                voiced = []; preroll.clear()
                in_speech = False; loud_run = quiet_run = 0
                if speech_frames * FRAME_MS >= 350:     # ignore clicks and coughs
                    yield pcm
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()


def write_wav(path: Path, pcm: bytes) -> None:
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(pcm)


# Words JARVIS hears most: biases recognition towards them ("Notepad", not
# "not bad"). Only names, no sentences: with whole commands in the prompt,
# whisper "heard" them in plain noise (2 s of hiss came out as "Open the
# computer." with full confidence) and JARVIS acted on words nobody said.
WHISPER_PROMPT_WORDS = ("Notepad, Terminal, Browser, Settings, Files, Calculator, Kryzen, Documents, Downloads, "
                        "apt install, Wi-Fi.")


def whisper_prompt() -> str:
    """Names only (see above), led by the name the user gave the AI."""
    name = AI_NAME[0].strip()
    return f"{name}, {WHISPER_PROMPT_WORDS}" if name else WHISPER_PROMPT_WORDS


WHISPER_PROMPT = WHISPER_PROMPT_WORDS        # whisper-server's start-up default

# A segment whisper itself thinks is not speech, or is very unsure of.
NO_SPEECH_MAX = 0.6
LOGPROB_MIN = -1.0


def transcribe_with_whisper(whisper_cli: str, model: str, wav: Path) -> str:
    out_prefix = wav.with_suffix("")
    cmd = [
        whisper_cli,
        "-m", model,
        "-f", str(wav),
        "-l", "en",
        "-t", str(min(8, os.cpu_count() or 4)),
        "-nt",                      # no timestamps
        "-sns",                     # no "(music)" / "[noise]" tokens
        "-nf",                      # no temperature fallback: fewer inventions
        "--prompt", whisper_prompt(), # bias towards the words the OS knows
        "-otxt",
        "-of", str(out_prefix),
    ]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    txt_path = out_prefix.with_suffix(".txt")
    if not txt_path.exists():
        return ""
    return txt_path.read_text(encoding="utf-8", errors="ignore").strip()


def run_whisper_loop(args: argparse.Namespace, sock: socket.socket) -> None:
    if not shutil.which("pw-record"):
        raise SystemExit("[bridge] pw-record is required for microphone capture on this host.")

    whisper_cli = find_whisper_cli(args.whisper_cli)
    if not whisper_cli:
        raise SystemExit(
            "[bridge] No whisper-cli found. Build whisper.cpp or pass --whisper-cli /path/to/whisper-cli."
        )

    args.model = pick_model(args.model)
    if not args.model or not Path(args.model).exists():
        raise SystemExit(f"[bridge] Whisper model not found: {args.model}")

    server = None
    server_exe = Path(whisper_cli).with_name("whisper-server")
    if server_exe.exists():
        try:
            server = WhisperServer(str(server_exe), args.model, 3)   # leave cores for the brain and voice
            HELPERS.append(server)
            print(f"[bridge] speech recognition: {Path(args.model).name}, kept loaded", flush=True)
        except RuntimeError as exc:
            print(f"[bridge] whisper-server unavailable ({exc}); loading the model per sentence", flush=True)

    fixed_wake = tuple(args.wake_word or ())
    # On the desktop the AI waits for its name (then listens for follow-ups
    # for a while): in conversation mode every TV line and every word said to
    # someone else became a request. --no-wake restores that mode.
    require_wake = not args.no_wake
    awaiting_command = False
    wake_deadline = 0.0
    startup_deadline = time.time() + args.startup_listen

    # The live voice is loaded when the AI is switched on (set_ai).
    print("[bridge] ready. The microphone opens only for voice commands or a spoken passphrase.", flush=True)
    if not args.no_host_tts:
        if host_tts_available():
            engine = "your recorded voice profile" if load_voice_profile().get("tts_cmd") else "spd-say (system voice)"
            print(f"[bridge] host TTS ready via {engine}", flush=True)
        else:
            print("[bridge] host TTS missing: install speech-dispatcher/espeak for real speech", flush=True)
    if require_wake:
        if args.startup_listen > 0:
            print(f"[bridge] first command can be spoken directly for {args.startup_listen:.0f}s", flush=True)
        print(f"[bridge] wake mode: say the AI's name before a command; follow-ups for {FOLLOW_UP_SECONDS:.0f}s after a reply.", flush=True)
    else:
        print("[bridge] conversation mode: forwarding speech after noise filtering.", flush=True)
    while True:
        if not mic_wanted():
            time.sleep(0.25)
            continue
        print("[bridge] microphone on", flush=True)
        for pcm in listen_utterances(args.target, max(args.seconds, 12.0), active=mic_wanted):
            now = time.time()
            if awaiting_command and now > wake_deadline:
                awaiting_command = False
                print("[bridge] wake timed out", flush=True)

            with tempfile.TemporaryDirectory(prefix="jarvis-voice-") as tmp:
                wav = Path(tmp) / "utterance.wav"
                write_wav(wav, pcm)
                started = time.time()
                transcript = (server.transcribe(wav) if server
                              else transcribe_with_whisper(whisper_cli, args.model, wav))
                if LOCKED[0] and server and server.last_unsure:
                    # sign-in: the passphrase matcher decides, so unsure words count too
                    transcript = (transcript + " " + server.last_unsure).strip()
                print(f"[bridge] heard in {time.time() - started:.1f}s: {transcript!r}", flush=True)
                transcript = clean_transcript(transcript)
                if not transcript:
                    continue
                # JARVIS started talking while this was being transcribed: what
                # was captured may include the start of its own reply.
                if SPEAKING.is_set():
                    continue
                if LOCKED[0]:
                    # sign-in: the passphrase matcher is the filter. Only JARVIS's
                    # own voice is held back; a repeated passphrase ("Kris is good.
                    # Kris is good.") is not whisper inventing words here.
                    if is_echo_of_speech(transcript):
                        print(f"[bridge] ignored self audio: {transcript}", flush=True)
                        continue
                    send_voice(sock, transcript)
                    continue
                if is_noise_or_self_audio(transcript):
                    print(f"[bridge] ignored noise/self audio: {transcript}", flush=True)
                    continue
                if not require_wake:
                    send_voice(sock, transcript)
                    continue

                woke, command = wake_command(transcript, fixed_wake or wake_words())
                following_up = (FOLLOW_UP_OPEN[0] and
                                time.time() - max(LAST_REPLY_END[0], LAST_SPEECH_END[0]) <= FOLLOW_UP_SECONDS)
                if woke and command:
                    send_voice(sock, command)
                    awaiting_command = False
                elif woke:
                    awaiting_command = True
                    wake_deadline = time.time() + args.wake_timeout
                    print("[bridge] wake heard; listening for command", flush=True)
                elif awaiting_command or following_up:
                    send_voice(sock, transcript)
                    awaiting_command = False
                    FOLLOW_UP_OPEN[0] = False        # one follow-up per answer; the reply reopens it
                elif args.startup_listen > 0 and time.time() <= startup_deadline:
                    send_voice(sock, transcript)
                else:
                    print(f"[bridge] not for the AI (say \"{AI_NAME[0] or 'its name'}\" first): {transcript}", flush=True)

        if not mic_wanted():
            print("[bridge] microphone off (nothing to listen for)", flush=True)

HELPERS: list = []                    # servers this bridge started, stopped when it ends


def stop_helpers() -> None:
    """QEMU closed: stop speech recognition, the language model and the voice
    engine. Left running they kept ~5 GB of RAM and several CPU cores busy,
    which made the next session swap and answer slowly."""
    for h in HELPERS:
        try:
            h.close()
        except Exception:
            pass
    try:
        import jarvis_brain
        if jarvis_brain.BRAIN_SERVER[0]:
            jarvis_brain.BRAIN_SERVER[0].close()
    except Exception:
        pass
    stop = load_voice_profile().get("tts_cmd")
    if stop and "kokoro_server.py" in " ".join(stop):
        try:
            subprocess.run([stop[0], stop[1], "--stop"], timeout=8, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except (OSError, subprocess.SubprocessError):
            pass


def install_cleanup() -> None:
    import atexit
    atexit.register(stop_helpers)

    def on_signal(signum, _frame):
        raise SystemExit(128 + signum)     # runs atexit
    for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        try:
            signal.signal(sig, on_signal)
        except (OSError, ValueError):
            pass


def run_stdin_loop(sock: socket.socket) -> None:
    print("[bridge] stdin mode. Type a transcript to inject, Ctrl+D to stop.", flush=True)
    for line in sys.stdin:
        send_voice(sock, line)


def main() -> int:
    try:                                              # QEMU may leave the terminal non-blocking;
        import os as _os, sys as _sys                 # a print must never crash the bridge
        _os.set_blocking(_sys.stdout.fileno(), True)
        _os.set_blocking(_sys.stderr.fileno(), True)
    except (OSError, ValueError, AttributeError):
        pass
    parser = argparse.ArgumentParser(description="Send host STT transcripts to JARVIS OS over QEMU COM2.")
    parser.add_argument("--socket", default="/tmp/jarvis-voice.sock", help="QEMU COM2 Unix socket.")
    parser.add_argument("--model", default=None,
                        help="Whisper model path (default: base.en, else small.en, else medium.en).")
    parser.add_argument("--whisper-cli", help="Path to whisper.cpp whisper-cli.")
    parser.add_argument("--seconds", type=float, default=4.0, help="Longest single utterance, in seconds (minimum 12).")
    parser.add_argument("--hold", type=float, default=1.0, help="Seconds to keep the socket open after --once.")
    parser.add_argument("--target", help="PipeWire target/source name for pw-record.")
    parser.add_argument("--list-sources", action="store_true", help="Show PipeWire devices and exit.")
    parser.add_argument("--wake-word", action="append", help="Wake word alias. Can be passed more than once.")
    parser.add_argument("--wake-timeout", type=float, default=10.0, help="Seconds to wait for a command after wake.")
    parser.add_argument("--startup-listen", type=float, default=20.0, help="Seconds to accept one direct command after boot.")
    parser.add_argument("--ready-repeat", type=float, default=18.0, help="Seconds to repeat guest bridge-ready handshakes after connecting.")
    parser.add_argument("--no-host-tts", action="store_true", help="Do not speak guest SAY messages on the host.")
    parser.add_argument("--async-host-tts", action="store_true", help="Do not wait for host TTS to finish.")
    parser.add_argument("--require-wake", action="store_true", help="Require a wake word before forwarding transcripts.")
    parser.add_argument("--no-wake", action="store_true", help="Forward every non-noise transcript (no wake word needed).")
    parser.add_argument("--stdin", action="store_true", help="Inject typed transcripts for bridge testing.")
    parser.add_argument("--no-brain", action="store_true", help="Do not run the language model (built-in replies only).")
    parser.add_argument("--brain-model", help="GGUF model for the brain (default: tools/models/brain/model.gguf).")
    parser.add_argument("--once", help="Inject one transcript and exit.")
    args = parser.parse_args()

    if args.list_sources:
        subprocess.run(["wpctl", "status"], check=False)
        return 0

    install_cleanup()
    sock = connect_socket(args.socket)
    print(f"[bridge] connected: {args.socket}", flush=True)
    # The language model starts when JARVIS OS says the AI is on (PREF:ai=1),
    # not before: with the AI switched off it never loads.
    global ONLINE
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import online_models
        ONLINE = online_models.Online(log=lambda m: print(m, flush=True))
    except Exception as exc:
        print(f"[bridge] online models unavailable: {exc}", flush=True)
    stop_reader = threading.Event()
    reader = threading.Thread(target=guest_reader, args=(sock, args, stop_reader), daemon=True)
    reader.start()
    ready = threading.Thread(target=ready_announcer, args=(sock, args, stop_reader), daemon=True)
    ready.start()

    try:
        if args.once:
            send_voice(sock, args.once)
            time.sleep(args.hold)
            return 0

        if args.stdin:
            run_stdin_loop(sock)
            return 0

        run_whisper_loop(args, sock)
        return 0
    finally:
        stop_reader.set()


if __name__ == "__main__":
    raise SystemExit(main())
