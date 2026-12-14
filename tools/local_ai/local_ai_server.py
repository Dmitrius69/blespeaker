#!/usr/bin/env python3
"""
Local OpenAI-compatible AI server for the AtomS3R Voice Pyramid.

The firmware speaks plain OpenAI-style HTTP:

    POST /v1/audio/transcriptions   multipart WAV  -> {"text": "..."}
    POST /v1/chat/completions       JSON           -> OpenAI chat completion
    POST /v1/audio/speech           JSON           -> WAV (audio/wav)

This script implements those three routes on one LAN port:

    STT  -> whisper.cpp server (kept running, model stays in RAM)
    TTS  -> Piper (onnxruntime, Russian voices)
    chat -> proxy to Ollama / any OpenAI-compatible upstream

Everything runs on the PC; the AtomS3R only needs Wi-Fi and this PC's LAN IP.
No cloud, no API key, no Docker.

Run it with the venv created by setup.ps1:

    tools\\local_ai\\.venv\\Scripts\\python.exe tools\\local_ai\\local_ai_server.py

Use --help for paths and ports.
"""

from __future__ import annotations

import argparse
import atexit
import io
import json
import os
import re
import socket
import subprocess
import sys
import threading
import time
import traceback
import urllib.error
import urllib.request
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

import numpy as np

try:  # piper >= 1.9 renamed the package
    from piper_tts import PiperVoice, SynthesisConfig
except ImportError:  # pragma: no cover - older piper
    from piper import PiperVoice, SynthesisConfig

ROOT = Path(__file__).resolve().parent
MAX_BODY = 8 * 1024 * 1024  # 8 MiB, device sends < 400 KiB
STT_RATE = 16000


# ---------------------------------------------------------------------------
#  Small helpers
# ---------------------------------------------------------------------------
def log(msg: str) -> None:
    print(f"[local-ai] {msg}", flush=True)


def http_json(url: str, payload: dict | bytes, timeout: float,
              headers: dict[str, str] | None = None) -> tuple[int, bytes, str]:
    if isinstance(payload, dict):
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        headers = {"Content-Type": "application/json", **(headers or {})}
    else:
        body = payload
        headers = dict(headers or {})

    req = urllib.request.Request(url, data=body, headers=headers, method="POST")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read(), resp.headers.get("Content-Type", "")
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read(), exc.headers.get("Content-Type", "")
    except urllib.error.URLError as exc:
        raise RuntimeError(f"upstream {url} is unreachable: {exc.reason}") from exc


def parse_multipart(body: bytes, content_type: str) -> dict[str, tuple[str | None, bytes]]:
    """Minimal multipart/form-data parser (no cgi module in Python 3.13+)."""
    match = re.search(r'boundary="?([^";]+)"?', content_type)
    if not match:
        raise ValueError("missing multipart boundary")
    boundary = match.group(1).encode("ascii")

    fields: dict[str, tuple[str | None, bytes]] = {}
    for raw in body.split(b"--" + boundary)[1:]:
        if raw.startswith(b"--"):
            break
        raw = raw.lstrip(b"\r\n")
        head, sep, data = raw.partition(b"\r\n\r\n")
        if not sep:
            continue
        if data.endswith(b"\r\n"):
            data = data[:-2]

        disposition = ""
        for line in head.split(b"\r\n"):
            key, _, value = line.partition(b":")
            if key.strip().lower() == b"content-disposition":
                disposition = value.strip().decode("utf-8", "replace")
                break
        name_match = re.search(r'name="([^"]*)"', disposition)
        if not name_match:
            continue
        file_match = re.search(r'filename="([^"]*)"', disposition)
        fields[name_match.group(1)] = (
            file_match.group(1) if file_match else None,
            data,
        )
    return fields


def wav_to_16k_mono(raw: bytes) -> bytes:
    """Decode PCM WAV and return a canonical 16 kHz mono s16le WAV."""
    with wave.open(io.BytesIO(raw), "rb") as src:
        channels = src.getnchannels()
        width = src.getsampwidth()
        rate = src.getframerate()
        frames = src.readframes(src.getnframes())

    if width == 2:
        pcm = np.frombuffer(frames, dtype="<i2").copy()
    elif width == 1:
        pcm = ((np.frombuffer(frames, dtype="u1").astype(np.int16) - 128) << 8)
    elif width == 4:
        pcm = (np.frombuffer(frames, dtype="<i4") >> 16).astype(np.int16)
    elif width == 3:
        b = np.frombuffer(frames, dtype="u1").reshape(-1, 3).astype(np.int32)
        pcm = (((b[:, 0] | (b[:, 1] << 8) | (b[:, 2] << 16)) << 8) >> 16).astype(np.int16)
    else:
        raise ValueError(f"unsupported WAV sample width: {width} bytes")

    if channels > 1:
        pcm = pcm.reshape(-1, channels).mean(axis=1).astype(np.int16)

    if rate != STT_RATE and len(pcm):
        out_len = max(1, int(round(len(pcm) * STT_RATE / rate)))
        src_x = np.linspace(0.0, 1.0, num=len(pcm), endpoint=False)
        dst_x = np.linspace(0.0, 1.0, num=out_len, endpoint=False)
        pcm = np.interp(dst_x, src_x, pcm).astype(np.int16)
        rate = STT_RATE

    out = io.BytesIO()
    with wave.open(out, "wb") as dst:
        dst.setnchannels(1)
        dst.setsampwidth(2)
        dst.setframerate(rate)
        dst.writeframes(pcm.tobytes())
    return out.getvalue()


def pcm_to_wav(pcm: np.ndarray, rate: int) -> bytes:
    out = io.BytesIO()
    with wave.open(out, "wb") as dst:
        dst.setnchannels(1)
        dst.setsampwidth(2)
        dst.setframerate(rate)
        dst.writeframes(pcm.astype("<i2").tobytes())
    return out.getvalue()


def tcp_ready(host: str, port: int) -> bool:
    try:
        with socket.create_connection((host, port), timeout=0.3):
            return True
    except OSError:
        return False


# ---------------------------------------------------------------------------
#  TTS (Piper, in-process)
# ---------------------------------------------------------------------------
class TtsEngine:
    def __init__(self, default_model: Path, voices_dir: Path):
        self.default_model = default_model
        self.voices_dir = voices_dir
        self._cache: dict[str, PiperVoice] = {}
        self._lock = threading.Lock()

    def voices(self) -> dict[str, Path]:
        found = {}
        if self.voices_dir.is_dir():
            for p in sorted(self.voices_dir.glob("*.onnx")):
                found[p.stem] = p
        if self.default_model.exists():
            found.setdefault(self.default_model.stem, self.default_model)
        return found

    def _voice(self, name: str | None) -> PiperVoice:
        voices = self.voices()
        path = None
        if name:
            for key, candidate in voices.items():
                if key == name or key.lower() == name.lower():
                    path = candidate
                    break
        if path is None:
            path = self.default_model if self.default_model.exists() else next(iter(voices.values()), None)
        if path is None:
            raise RuntimeError("no Piper voice model found; run setup.ps1")

        key = str(path)
        with self._lock:
            voice = self._cache.get(key)
            if voice is None:
                log(f"loading Piper voice: {path.name}")
                voice = PiperVoice.load(path)
                self._cache[key] = voice
            return voice

    def synthesize(self, text: str, voice_name: str | None,
                   speed: float | None) -> bytes:
        text = (text or "").strip()
        if not text:
            raise ValueError("empty input")
        if len(text) > 2000:
            text = text[:2000]

        voice = self._voice(voice_name)
        syn = SynthesisConfig(sentence_silence=0.12)
        if speed:
            speed = max(0.5, min(2.0, float(speed)))
            syn.length_scale = 1.0 / speed

        with self._lock:
            chunks = [c for c in voice.synthesize(text, syn_config=syn)
                      if c.audio_int16_array is not None and len(c.audio_int16_array)]
            if not chunks:
                raise RuntimeError("Piper produced no audio")
            rate = chunks[0].sample_rate
            pcm = np.concatenate([c.audio_int16_array for c in chunks])
        return pcm_to_wav(pcm, rate)


# ---------------------------------------------------------------------------
#  STT (whisper.cpp server child process)
# ---------------------------------------------------------------------------
class SttEngine:
    def __init__(self, binary: Path, model: Path, port: int,
                 threads: int, language: str):
        self.binary = binary
        self.model = model
        self.port = port
        self.threads = threads
        self.language = language
        self.proc: subprocess.Popen | None = None
        self.log_path = ROOT / "whisper-server.log"
        self._lock = threading.Lock()

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def start(self) -> None:
        if not self.binary.exists():
            log(f"STT disabled: {self.binary} not found (run setup.ps1)")
            return
        if not self.model.exists():
            log(f"STT disabled: model {self.model} not found (run setup.ps1)")
            return
        if tcp_ready("127.0.0.1", self.port):
            log(f"using existing whisper-server on port {self.port}")
            return

        cmd = [
            str(self.binary),
            "-m", str(self.model),
            "--host", "127.0.0.1",
            "--port", str(self.port),
            "-l", self.language,
            "-t", str(self.threads),
            "-nt",
        ]
        log("starting whisper-server: " + " ".join(cmd))
        logf = open(self.log_path, "ab", buffering=0)
        self.proc = subprocess.Popen(
            cmd,
            cwd=str(self.binary.parent),
            stdout=logf,
            stderr=subprocess.STDOUT,
            stdin=subprocess.DEVNULL,
        )
        for _ in range(240):
            if self.proc.poll() is not None:
                log(f"whisper-server exited with {self.proc.returncode}; see {self.log_path}")
                return
            if tcp_ready("127.0.0.1", self.port):
                log(f"whisper-server ready on {self.base_url}")
                return
            time.sleep(0.25)
        log("whisper-server did not become ready in 60 s")

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()

    def transcribe(self, wav: bytes, language: str | None) -> str:
        if not tcp_ready("127.0.0.1", self.port):
            raise RuntimeError("whisper-server is not running")

        canonical = wav_to_16k_mono(wav)
        boundary = "----blespeakerLocalAiBoundary"
        fields = {
            "language": (language or self.language),
            "response_format": "json",
            "temperature": "0.0",
        }
        chunks: list[bytes] = []
        for name, value in fields.items():
            chunks.append(
                f'--{boundary}\r\nContent-Disposition: form-data; name="{name}"\r\n\r\n{value}\r\n'.encode()
            )
        chunks.append(
            f'--{boundary}\r\nContent-Disposition: form-data; name="file"; '
            f'filename="speech.wav"\r\nContent-Type: audio/wav\r\n\r\n'.encode()
        )
        chunks.append(canonical)
        chunks.append(f"\r\n--{boundary}--\r\n".encode())
        body = b"".join(chunks)

        status, data, _ = http_json(
            f"{self.base_url}/inference",
            body,
            timeout=120,
            headers={"Content-Type": f"multipart/form-data; boundary={boundary}"},
        )
        if status != 200:
            raise RuntimeError(f"whisper-server HTTP {status}: {data[:300]!r}")

        payload = json.loads(data.decode("utf-8", "replace"))
        if isinstance(payload, list):
            payload = payload[0] if payload else {}
        text = (payload.get("text") or "").strip()
        return text


# ---------------------------------------------------------------------------
#  HTTP handler
# ---------------------------------------------------------------------------
class App:
    def __init__(self, tts: TtsEngine, stt: SttEngine, chat_upstream: str,
                 chat_reasoning_effort: str = "none"):
        self.tts = tts
        self.stt = stt
        self.chat_upstream = chat_upstream.rstrip("/")
        self.chat_reasoning_effort = chat_reasoning_effort.strip()
        self.chat_is_ollama = bool(re.search(r"(^|//)([^/]*:)?11434(/|$)", self.chat_upstream)) \
            or "ollama" in self.chat_upstream.lower()


class Handler(BaseHTTPRequestHandler):
    server_version = "blespeaker-local-ai/1.0"
    app: App  # set by factory below

    def log_message(self, fmt: str, *args) -> None:
        log(f"{self.address_string()} {fmt % args}")

    # -- response helpers ---------------------------------------------------
    def _send(self, status: int, body: bytes, content_type: str) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _json(self, status: int, payload: dict) -> None:
        self._send(status, json.dumps(payload, ensure_ascii=False).encode("utf-8"),
                   "application/json; charset=utf-8")

    def _error(self, status: int, message: str) -> None:
        log(f"error {status}: {message}")
        self._json(status, {"error": {"message": message}})

    def _read_body(self) -> bytes:
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0:
            raise ValueError("empty request body")
        if length > MAX_BODY:
            raise ValueError(f"body too large: {length} bytes")
        return self.rfile.read(length)

    # -- routes -------------------------------------------------------------
    def do_GET(self) -> None:
        path = self.path.split("?", 1)[0].rstrip("/")
        if path in ("/health", "/"):
            chat_ready = False
            parsed = urlparse(self.app.chat_upstream)
            if parsed.hostname:
                chat_ready = tcp_ready(parsed.hostname,
                                       parsed.port or (443 if parsed.scheme == "https" else 80))
            self._json(200, {
                "status": "ok",
                "stt": tcp_ready("127.0.0.1", self.app.stt.port),
                "tts": True,
                "chat": chat_ready,
                "chat_upstream": self.app.chat_upstream,
                "voices": sorted(self.app.tts.voices()),
                "whisper_model": self.app.stt.model.name,
            })
        elif path == "/v1/models":
            models = [{"id": "whisper-local", "object": "model"},
                      {"id": "piper-local", "object": "model"}]
            for name in sorted(self.app.tts.voices()):
                models.append({"id": name, "object": "model"})
            self._json(200, {"object": "list", "data": models})
        else:
            self._error(404, f"unknown path: {path}")

    def do_POST(self) -> None:
        path = self.path.split("?", 1)[0].rstrip("/")
        try:
            if path == "/v1/audio/transcriptions":
                self._handle_stt()
            elif path == "/v1/audio/speech":
                self._handle_tts()
            elif path == "/v1/chat/completions":
                self._handle_chat()
            else:
                self._error(404, f"unknown path: {path}")
        except ValueError as exc:
            self._error(400, str(exc))
        except RuntimeError as exc:
            self._error(503, str(exc))
        except Exception as exc:  # noqa: BLE001
            traceback.print_exc()
            self._error(500, f"{type(exc).__name__}: {exc}")

    def _handle_stt(self) -> None:
        content_type = self.headers.get("Content-Type", "")
        if "multipart/form-data" not in content_type:
            raise ValueError("expected multipart/form-data")
        fields = parse_multipart(self._read_body(), content_type)
        upload = fields.get("file")
        if not upload or not upload[1]:
            raise ValueError("missing 'file' field")
        language = fields.get("language", (None, b"ru"))[1].decode("utf-8", "replace")
        text = self.app.stt.transcribe(upload[1], language)
        log(f"STT -> {text!r}")
        self._json(200, {"text": text})

    def _handle_tts(self) -> None:
        payload = json.loads(self._read_body().decode("utf-8", "replace"))
        text = payload.get("input") or ""
        fmt = (payload.get("response_format") or "wav").lower()
        if fmt not in ("wav", "pcm"):
            raise ValueError(f"unsupported response_format '{fmt}'; this server returns WAV")
        voice = payload.get("voice") or payload.get("model")
        wav = self.app.tts.synthesize(text, voice, payload.get("speed"))
        log(f"TTS {len(text)} chars -> {len(wav)} bytes")
        self._send(200, wav, "audio/wav")

    def _handle_chat(self) -> None:
        if not self.app.chat_upstream:
            raise RuntimeError("chat proxy is disabled")

        payload = json.loads(self._read_body().decode("utf-8", "replace"))
        if not isinstance(payload, dict):
            raise ValueError("chat payload must be a JSON object")
        payload.setdefault("stream", False)

        # Qwen3 / other hybrid reasoning models spend the whole token budget on
        # "thinking" and return an empty content field. Ollama understands
        # reasoning_effort=none; inject it for local Ollama endpoints so the
        # device gets a short spoken answer instead of silence.
        if (self.app.chat_is_ollama and self.app.chat_reasoning_effort
                and "reasoning_effort" not in payload):
            payload["reasoning_effort"] = self.app.chat_reasoning_effort

        headers = {"Content-Type": "application/json"}
        if self.headers.get("Authorization"):
            headers["Authorization"] = self.headers["Authorization"]

        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        status, data, content_type = http_json(
            f"{self.app.chat_upstream}/chat/completions", body, timeout=180,
            headers=headers,
        )

        # Fallback if the upstream ignored the hint: retry once with reasoning
        # disabled. Only do this where the field is known to be accepted.
        if (status == 200 and not self._chat_content(data)
                and (self.app.chat_is_ollama or "reasoning_effort" in payload)):
            retry = dict(payload)
            retry["reasoning_effort"] = self.app.chat_reasoning_effort or "none"
            log("chat returned empty content; retrying with reasoning disabled")
            status, data, content_type = http_json(
                f"{self.app.chat_upstream}/chat/completions",
                json.dumps(retry, ensure_ascii=False).encode("utf-8"),
                timeout=180, headers=headers,
            )

        if status != 200:
            log(f"chat upstream HTTP {status}: {data[:300]!r}")
        elif not self._chat_content(data):
            self._error(502, "chat model returned no content (only reasoning); "
                            "use an instruct model or set reasoning_effort=none")
            return

        self._send(status, data, content_type or "application/json")

    @staticmethod
    def _chat_content(data: bytes) -> str:
        try:
            payload = json.loads(data.decode("utf-8", "replace"))
            return (payload.get("choices", [{}])[0]
                    .get("message", {}).get("content") or "").strip()
        except (ValueError, AttributeError, IndexError, TypeError):
            return ""


def handler_factory(app: App):
    class BoundHandler(Handler):
        pass
    BoundHandler.app = app
    return BoundHandler


# ---------------------------------------------------------------------------
#  main
# ---------------------------------------------------------------------------
def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Local STT/TTS/chat server for blespeaker")
    p.add_argument("--host", default="0.0.0.0", help="listen address (default: all interfaces)")
    p.add_argument("--port", type=int, default=8000)
    p.add_argument("--whisper-bin", type=Path,
                   default=ROOT / "whisper" / "Release" / "whisper-server.exe")
    p.add_argument("--whisper-model", type=Path,
                   default=ROOT / "models" / "ggml-small.bin")
    p.add_argument("--whisper-port", type=int, default=18080)
    p.add_argument("--threads", type=int, default=max(1, (os.cpu_count() or 4) // 2))
    p.add_argument("--lang", default="ru")
    p.add_argument("--no-stt", action="store_true", help="do not start whisper-server")
    p.add_argument("--voice-model", type=Path,
                   default=ROOT / "voices" / "ru_RU-irina-medium.onnx")
    p.add_argument("--voices-dir", type=Path, default=ROOT / "voices")
    p.add_argument("--chat-upstream", default="http://127.0.0.1:11434/v1",
                   help="OpenAI-compatible base URL; empty string disables /chat/completions")
    p.add_argument("--chat-reasoning-effort", default="none",
                   help="injected into Ollama chat requests (empty string disables); "
                        "prevents Qwen3-style models from spending the reply on thinking")
    p.add_argument("--lan-ip", default="",
                   help="address shown in the startup log (otherwise auto-detected)")
    return p


def main() -> int:
    args = build_parser().parse_args()
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except AttributeError:  # pragma: no cover
        pass

    tts = TtsEngine(args.voice_model, args.voices_dir)
    stt = SttEngine(args.whisper_bin, args.whisper_model, args.whisper_port,
                    args.threads, args.lang)
    atexit.register(stt.stop)
    if not args.no_stt:
        stt.start()

    app = App(tts, stt, args.chat_upstream, args.chat_reasoning_effort)
    httpd = ThreadingHTTPServer((args.host, args.port), handler_factory(app))
    httpd.daemon_threads = True

    lan_ip = args.lan_ip or "127.0.0.1"
    if not args.lan_ip:
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.connect(("8.8.8.8", 80))
                lan_ip = s.getsockname()[0]
        except OSError:
            pass

    log(f"listening on http://{args.host}:{args.port} (LAN: http://{lan_ip}:{args.port}/v1)")
    log(f"voices: {', '.join(sorted(tts.voices())) or '<none>'}")
    log(f"chat upstream: {args.chat_upstream or '<disabled>'}")
    log("press Ctrl+C to stop")

    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        log("shutting down")
    finally:
        httpd.server_close()
        stt.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
