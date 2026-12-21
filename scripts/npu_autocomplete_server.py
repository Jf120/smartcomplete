#!/usr/bin/env python3
"""Battery-friendly OpenAI-compatible local autocomplete server for Intel NPU (OpenVINO GenAI).

Serves on 127.0.0.1:11439 by default (alongside Omarchy's 11435+ local-model ports) so both
SmartComplete and other local tools/agents can share the same lightweight bilingual model.

Endpoints:
  GET  /health               -> {"status": "ok", "device": ..., "model": ..., "loaded": ...}
  GET  /v1/models            -> OpenAI-compatible model listing
  POST /v1/completions       -> Fast raw 1-3 word continuations for SmartComplete
  POST /v1/chat/completions  -> Chat completions for general local helper/agent tasks
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import signal
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any


DEFAULT_MODEL_NAME = "llama-3.2-1b-npu-ov"
DEFAULT_MODEL_DIR = str(
    Path.home() / ".local" / "share" / "smartcomplete" / "models" / "llama-3.2-1b-npu-ov"
)
DEFAULT_CACHE_DIR = str(
    Path.home() / ".cache" / "smartcomplete" / "openvino-npu-cache"
)
CONTINUATION_PREFIX = (
    "Continue this phrase with the next 1-3 words only (same language, no quotes):\n"
)
# Keep wrapped prompts comfortably below NPU MAX_PROMPT_LEN=128 tokens.
MAX_CONTINUATION_CONTEXT_CHARS = 220


def _wrap_continuation_prompt(prompt: str) -> str:
    ctx = prompt
    if len(ctx) > MAX_CONTINUATION_CONTEXT_CHARS:
        ctx = ctx[-MAX_CONTINUATION_CONTEXT_CHARS:]
        # Avoid starting mid-word when trimming from the left.
        sp = ctx.find(" ")
        if 0 < sp < len(ctx) - 1:
            ctx = ctx[sp + 1 :]
    return f"{CONTINUATION_PREFIX}{ctx}"


def _clean_continuation(text: str, prompt: str) -> str:
    cleaned = text.strip()
    if len(cleaned) >= 2 and cleaned[0] in ('"', "'", "“", "‘") and cleaned[-1] in ('"', "'", "”", "’"):
        cleaned = cleaned[1:-1].strip()
    # Strip echoed prompt prefix (case-insensitive) if the instruct model repeats it.
    prompt_stripped = prompt.strip()
    if prompt_stripped and cleaned.lower().startswith(prompt_stripped.lower()):
        cleaned = cleaned[len(prompt_stripped) :].lstrip(" ,:;-\t")
    if cleaned and prompt.endswith(" ") and not cleaned.startswith(" "):
        return cleaned
    return f" {cleaned}" if cleaned and not prompt.endswith(" ") and not cleaned[0] in ".,;:!?)']\"”’" else cleaned


def _mock_complete(prompt: str) -> str:
    low = prompt.lower().strip()
    if any(tok in low for tok in ("mañana", "manana", "hola", "gracias", "buenos", "vamos", "estás", "como")):
        if low.endswith("buenos"):
            return " días amigos"
        if low.endswith("muchas"):
            return " gracias por"
        return " mañana temprano"
    if low.endswith("see you"):
        return " tomorrow morning"
    if low.endswith("looking forward"):
        return " to hearing from"
    if low.endswith("thank you"):
        return " for your help"
    return " right now"


class OpenVinoGenAiPy:
    """Native Python wrapper around Intel's openvino-genai wheel (AVX2-enabled NPU plugin)."""

    def __init__(self) -> None:
        import openvino_genai as ov_genai  # type: ignore[import-not-found]

        self._ov_genai = ov_genai

    def create_pipeline(self, model_dir: str, device: str, cache_dir: str) -> Any:
        if device == "NPU":
            try:
                return self._ov_genai.LLMPipeline(
                    model_dir,
                    "NPU",
                    CACHE_DIR=cache_dir,
                    MAX_PROMPT_LEN=128,
                    MIN_RESPONSE_LEN=16,
                )
            except Exception:  # noqa: BLE001
                return self._ov_genai.LLMPipeline(model_dir, "NPU", CACHE_DIR=cache_dir)
        return self._ov_genai.LLMPipeline(model_dir, device)

    def free_pipeline(self, pipe: Any) -> None:
        del pipe

    def generate(
        self,
        pipe: Any,
        prompt: str,
        max_tokens: int,
        temperature: float,
        apply_chat_template: bool = True,
    ) -> str:
        cfg = self._ov_genai.GenerationConfig()
        cfg.max_new_tokens = int(max_tokens)
        do_sample = temperature > 0.0
        cfg.do_sample = do_sample
        if do_sample:
            cfg.temperature = float(temperature)
        if hasattr(cfg, "apply_chat_template"):
            cfg.apply_chat_template = apply_chat_template
        return str(pipe.generate(prompt, cfg))


class OpenVinoGenAiC:
    """Thin ctypes wrapper around Omarchy's /usr/lib/libopenvino_genai_c.so C API."""

    def __init__(self, lib_path: str = "/usr/lib/libopenvino_genai_c.so") -> None:
        self.lib = ctypes.CDLL(lib_path)
        self.lib.ov_genai_llm_pipeline_create.restype = ctypes.c_int
        self.lib.ov_genai_llm_pipeline_free.argtypes = [ctypes.c_void_p]
        self.lib.ov_genai_llm_pipeline_generate.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_void_p),
        ]
        self.lib.ov_genai_llm_pipeline_generate.restype = ctypes.c_int
        self.lib.ov_genai_generation_config_create.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
        self.lib.ov_genai_generation_config_create.restype = ctypes.c_int
        self.lib.ov_genai_generation_config_free.argtypes = [ctypes.c_void_p]
        self.lib.ov_genai_generation_config_set_max_new_tokens.argtypes = [
            ctypes.c_void_p,
            ctypes.c_size_t,
        ]
        self.lib.ov_genai_generation_config_set_max_new_tokens.restype = ctypes.c_int
        self.lib.ov_genai_generation_config_set_do_sample.argtypes = [
            ctypes.c_void_p,
            ctypes.c_bool,
        ]
        self.lib.ov_genai_generation_config_set_do_sample.restype = ctypes.c_int
        self.lib.ov_genai_generation_config_set_temperature.argtypes = [
            ctypes.c_void_p,
            ctypes.c_float,
        ]
        self.lib.ov_genai_generation_config_set_temperature.restype = ctypes.c_int
        self.lib.ov_genai_decoded_results_get_string.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.POINTER(ctypes.c_size_t),
        ]
        self.lib.ov_genai_decoded_results_get_string.restype = ctypes.c_int
        self.lib.ov_genai_decoded_results_free.argtypes = [ctypes.c_void_p]

    def create_pipeline(self, model_dir: str, device: str, cache_dir: str) -> ctypes.c_void_p:
        model_b = model_dir.encode("utf-8")
        dev_b = device.encode("utf-8")
        cache_b = cache_dir.encode("utf-8")
        if device == "NPU":
            attempts = [
                (
                    6,
                    (
                        ctypes.c_char_p(b"CACHE_DIR"),
                        ctypes.c_char_p(cache_b),
                        ctypes.c_char_p(b"MAX_PROMPT_LEN"),
                        ctypes.c_char_p(b"128"),
                        ctypes.c_char_p(b"MIN_RESPONSE_LEN"),
                        ctypes.c_char_p(b"16"),
                    ),
                ),
                (2, (ctypes.c_char_p(b"CACHE_DIR"), ctypes.c_char_p(cache_b))),
            ]
        else:
            attempts = [(0, ())]

        last_rc = -1
        for nargs, extra in attempts:
            pipe = ctypes.c_void_p()
            rc = self.lib.ov_genai_llm_pipeline_create(
                ctypes.c_char_p(model_b),
                ctypes.c_char_p(dev_b),
                ctypes.c_size_t(nargs),
                ctypes.byref(pipe),
                *extra,
            )
            if rc == 0 and pipe.value:
                return pipe
            last_rc = rc
        raise RuntimeError(f"ov_genai_llm_pipeline_create({device}) failed with status {last_rc}")

    def free_pipeline(self, pipe: ctypes.c_void_p | None) -> None:
        if pipe and pipe.value:
            self.lib.ov_genai_llm_pipeline_free(pipe)

    def generate(
        self,
        pipe: ctypes.c_void_p,
        prompt: str,
        max_tokens: int,
        temperature: float,
        apply_chat_template: bool = True,
    ) -> str:
        del apply_chat_template  # C API wrapper uses default template behavior
        cfg = ctypes.c_void_p()
        res = ctypes.c_void_p()
        try:
            rc = self.lib.ov_genai_generation_config_create(ctypes.byref(cfg))
            if rc != 0 or not cfg.value:
                raise RuntimeError(f"ov_genai_generation_config_create failed with status {rc}")
            self.lib.ov_genai_generation_config_set_max_new_tokens(
                cfg, ctypes.c_size_t(max_tokens)
            )
            do_sample = temperature > 0.0
            self.lib.ov_genai_generation_config_set_do_sample(cfg, ctypes.c_bool(do_sample))
            if do_sample:
                self.lib.ov_genai_generation_config_set_temperature(
                    cfg, ctypes.c_float(temperature)
                )

            rc = self.lib.ov_genai_llm_pipeline_generate(
                pipe,
                ctypes.c_char_p(prompt.encode("utf-8")),
                cfg,
                None,
                ctypes.byref(res),
            )
            if rc != 0 or not res.value:
                raise RuntimeError(f"ov_genai_llm_pipeline_generate failed with status {rc}")

            size = ctypes.c_size_t(0)
            rc = self.lib.ov_genai_decoded_results_get_string(res, None, ctypes.byref(size))
            if rc != 0:
                raise RuntimeError(f"ov_genai_decoded_results_get_string(size) failed: {rc}")
            buf = ctypes.create_string_buffer(size.value + 1)
            rc = self.lib.ov_genai_decoded_results_get_string(res, buf, ctypes.byref(size))
            if rc != 0:
                raise RuntimeError(f"ov_genai_decoded_results_get_string(copy) failed: {rc}")
            return buf.value.decode("utf-8", errors="replace")
        finally:
            if res.value:
                self.lib.ov_genai_decoded_results_free(res)
            if cfg.value:
                self.lib.ov_genai_generation_config_free(cfg)


class InferenceBackend:
    """Thread-safe wrapper around OpenVINO GenAI (Python wheel preferred, C API fallback)."""

    def __init__(
        self,
        model_dir: str,
        model_name: str,
        device: str,
        cache_dir: str,
        idle_unload_seconds: int,
        mock: bool,
    ) -> None:
        self.model_dir = model_dir
        self.model_name = model_name
        self.requested_device = device.upper()
        self.active_device = "MOCK" if mock else self.requested_device
        self.backend_impl = "mock" if mock else "uninitialized"
        self.cache_dir = cache_dir
        self.idle_unload_seconds = max(0, idle_unload_seconds)
        self.mock = mock

        self._lock = threading.Lock()
        self._ov: OpenVinoGenAiPy | OpenVinoGenAiC | None = None
        self._pipe: Any = None
        self._last_used = time.monotonic()
        self._stop_event = threading.Event()
        self._reaper: threading.Thread | None = None

        if not self.mock:
            self._ensure_loaded_locked()
            if self.idle_unload_seconds > 0:
                self._reaper = threading.Thread(target=self._idle_reaper_loop, daemon=True)
                self._reaper.start()

    def stop(self) -> None:
        self._stop_event.set()
        with self._lock:
            if self._ov is not None and self._pipe is not None:
                self._ov.free_pipeline(self._pipe)
            self._pipe = None

    def is_loaded(self) -> bool:
        if self.mock:
            return True
        with self._lock:
            return self._pipe is not None

    def _idle_reaper_loop(self) -> None:
        # Poll gently only when idle-unload is explicitly configured.
        interval = max(10, min(60, self.idle_unload_seconds // 4))
        while not self._stop_event.wait(interval):
            with self._lock:
                if (
                    self._pipe is not None
                    and time.monotonic() - self._last_used >= self.idle_unload_seconds
                ):
                    if self._ov is not None:
                        self._ov.free_pipeline(self._pipe)
                    self._pipe = None
                    print("[smartcomplete-npu] Unloaded idle model to save RAM/power", flush=True)

    def _ensure_loaded_locked(self) -> None:
        if self.mock or self._pipe is not None:
            return
        if self._ov is None:
            try:
                self._ov = OpenVinoGenAiPy()
                self.backend_impl = "openvino_genai_py"
            except ImportError:
                self._ov = OpenVinoGenAiC()
                self.backend_impl = "openvino_genai_c"

        Path(self.cache_dir).mkdir(parents=True, exist_ok=True)
        candidates = (
            ["NPU", "CPU"] if self.requested_device in ("NPU", "AUTO") else [self.requested_device]
        )
        last_err: Exception | None = None
        for dev in candidates:
            try:
                print(f"[smartcomplete-npu] Loading {self.model_dir} on {dev}...", flush=True)
                t0 = time.monotonic()
                self._pipe = self._ov.create_pipeline(self.model_dir, dev, self.cache_dir)
                self.active_device = dev
                self._last_used = time.monotonic()
                print(
                    f"[smartcomplete-npu] Ready on {dev} in {time.monotonic() - t0:.2f}s",
                    flush=True,
                )
                return
            except Exception as exc:  # noqa: BLE001
                last_err = exc
                hint = ""
                if dev == "NPU" and not os.access("/dev/accel/accel0", os.R_OK | os.W_OK):
                    hint = " (hint: /dev/accel/accel0 not rw; add user to 'render' group or run setfacl)"
                print(
                    f"[smartcomplete-npu] Failed to init on {dev}: {exc}{hint}",
                    file=sys.stderr,
                    flush=True,
                )
        raise RuntimeError(f"Could not load model on {candidates}: {last_err}")

    def _apply_stops(self, text: str, stops: list[str] | None) -> str:
        if not stops:
            return text
        cut = len(text)
        for s in stops:
            if not s:
                continue
            idx = text.find(s)
            if idx != -1 and idx < cut:
                cut = idx
        return text[:cut]

    def _raw_generate(
        self,
        prompt: str,
        max_tokens: int,
        temperature: float,
        stops: list[str] | None,
        apply_chat_template: bool = True,
    ) -> str:
        with self._lock:
            self._ensure_loaded_locked()
            self._last_used = time.monotonic()
            assert self._ov is not None and self._pipe is not None
            result = self._ov.generate(
                self._pipe,
                prompt=prompt,
                max_tokens=max_tokens,
                temperature=temperature,
                apply_chat_template=apply_chat_template,
            )
            return self._apply_stops(result, stops)

    def complete(self, prompt: str, max_tokens: int, temperature: float, stops: list[str] | None) -> str:
        max_tokens = max(1, min(int(max_tokens), 256))
        if self.mock:
            return self._apply_stops(_mock_complete(prompt), stops)

        wrapped = _wrap_continuation_prompt(prompt)
        raw = self._raw_generate(
            wrapped,
            max_tokens=max_tokens,
            temperature=temperature,
            stops=stops,
            apply_chat_template=True,
        )
        return _clean_continuation(raw, prompt)

    def chat(self, messages: list[dict[str, Any]], max_tokens: int, temperature: float) -> str:
        max_tokens = max(1, min(int(max_tokens), 512))
        if self.mock:
            user_text = ""
            for msg in reversed(messages):
                if isinstance(msg, dict) and msg.get("role") == "user":
                    user_text = str(msg.get("content", ""))
                    break
            return f"Mock reply from {self.model_name} ({self.active_device}): {user_text[:60]}"

        lines: list[str] = []
        for msg in messages:
            if not isinstance(msg, dict):
                continue
            role = str(msg.get("role", "user")).strip().capitalize()
            content = str(msg.get("content", "")).strip()
            if content:
                lines.append(f"{role}: {content}")
        lines.append("Assistant:")
        prompt = "\n".join(lines)
        return self._raw_generate(
            prompt,
            max_tokens=max_tokens,
            temperature=temperature,
            stops=["\nUser:"],
            apply_chat_template=True,
        )


def make_handler(backend: InferenceBackend) -> type[BaseHTTPRequestHandler]:
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
            if os.environ.get("SMARTCOMPLETE_NPU_DEBUG") == "1":
                super().log_message(format, *args)

        def _send_json(self, status: int, payload: dict[str, Any]) -> None:
            raw = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            self.wfile.write(raw)

        def _read_json(self) -> dict[str, Any] | None:
            length_raw = self.headers.get("Content-Length", "0")
            try:
                length = int(length_raw)
            except ValueError:
                self._send_json(400, {"error": {"message": "Invalid Content-Length"}})
                return None
            if length < 0 or length > 256 * 1024:
                self._send_json(413, {"error": {"message": "Payload too large"}})
                return None
            body = self.rfile.read(length) if length > 0 else b"{}"
            try:
                parsed = json.loads(body.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError) as exc:
                self._send_json(400, {"error": {"message": f"Invalid JSON: {exc}"}})
                return None
            if not isinstance(parsed, dict):
                self._send_json(400, {"error": {"message": "Expected JSON object"}})
                return None
            return parsed

        def do_GET(self) -> None:  # noqa: N802
            path = self.path.split("?", 1)[0]
            if path == "/health":
                self._send_json(
                    200,
                    {
                        "status": "ok",
                        "device": backend.active_device,
                        "backend": backend.backend_impl,
                        "model": backend.model_name,
                        "loaded": backend.is_loaded(),
                    },
                )
                return
            if path == "/v1/models":
                self._send_json(
                    200,
                    {
                        "object": "list",
                        "data": [
                            {
                                "id": backend.model_name,
                                "object": "model",
                                "owned_by": "smartcomplete-local-npu",
                            }
                        ],
                    },
                )
                return
            self._send_json(404, {"error": {"message": "Not found"}})

        def do_POST(self) -> None:  # noqa: N802
            path = self.path.split("?", 1)[0]
            payload = self._read_json()
            if payload is None:
                return

            now = int(time.time())
            try:
                if path == "/v1/completions":
                    prompt = str(payload.get("prompt", ""))
                    max_tokens = int(payload.get("max_tokens", 12))
                    temperature = float(payload.get("temperature", 0.0))
                    stop_raw = payload.get("stop")
                    if isinstance(stop_raw, str):
                        stops = [stop_raw]
                    elif isinstance(stop_raw, list):
                        stops = [str(s) for s in stop_raw]
                    else:
                        stops = None

                    text = backend.complete(prompt, max_tokens=max_tokens, temperature=temperature, stops=stops)
                    self._send_json(
                        200,
                        {
                            "id": f"cmpl-sc-{now}",
                            "object": "text_completion",
                            "created": now,
                            "model": backend.model_name,
                            "choices": [{"index": 0, "text": text, "finish_reason": "stop"}],
                        },
                    )
                    return

                if path == "/v1/chat/completions":
                    messages = payload.get("messages", [])
                    if not isinstance(messages, list):
                        self._send_json(400, {"error": {"message": "'messages' must be a list"}})
                        return
                    max_tokens = int(payload.get("max_tokens", 120))
                    temperature = float(payload.get("temperature", 0.2))
                    content = backend.chat(messages, max_tokens=max_tokens, temperature=temperature)
                    self._send_json(
                        200,
                        {
                            "id": f"chatcmpl-sc-{now}",
                            "object": "chat.completion",
                            "created": now,
                            "model": backend.model_name,
                            "choices": [
                                {
                                    "index": 0,
                                    "message": {"role": "assistant", "content": content},
                                    "finish_reason": "stop",
                                }
                            ],
                        },
                    )
                    return

                self._send_json(404, {"error": {"message": "Not found"}})
            except Exception as exc:  # noqa: BLE001
                self._send_json(500, {"error": {"message": str(exc)}})

    return Handler


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="SmartComplete Intel NPU OpenAI-compatible server")
    parser.add_argument("--host", default=os.environ.get("SMARTCOMPLETE_NPU_HOST", "127.0.0.1"))
    parser.add_argument(
        "--port", type=int, default=int(os.environ.get("SMARTCOMPLETE_NPU_PORT", "11439"))
    )
    parser.add_argument(
        "--model-dir", default=os.environ.get("SMARTCOMPLETE_NPU_MODEL_DIR", DEFAULT_MODEL_DIR)
    )
    parser.add_argument(
        "--model-name", default=os.environ.get("SMARTCOMPLETE_NPU_MODEL_NAME", DEFAULT_MODEL_NAME)
    )
    parser.add_argument(
        "--device",
        default=os.environ.get("SMARTCOMPLETE_NPU_DEVICE", "NPU"),
        choices=["NPU", "CPU", "AUTO", "GPU"],
    )
    parser.add_argument(
        "--cache-dir", default=os.environ.get("SMARTCOMPLETE_NPU_CACHE_DIR", DEFAULT_CACHE_DIR)
    )
    parser.add_argument(
        "--idle-unload-seconds",
        type=int,
        default=int(os.environ.get("SMARTCOMPLETE_NPU_IDLE_UNLOAD", "0")),
        help="Unload model after N idle seconds to save RAM/power (0 = keep loaded).",
    )
    parser.add_argument(
        "--mock", action="store_true", help="Run without OpenVINO weights (for tests/smoke checks)."
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    backend = InferenceBackend(
        model_dir=args.model_dir,
        model_name=args.model_name,
        device=args.device,
        cache_dir=args.cache_dir,
        idle_unload_seconds=args.idle_unload_seconds,
        mock=args.mock,
    )
    server = ThreadingHTTPServer((args.host, args.port), make_handler(backend))
    server.daemon_threads = True

    def _shutdown(_signum: int, _frame: Any) -> None:
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _shutdown)
    signal.signal(signal.SIGINT, _shutdown)

    bound_host, bound_port = server.server_address[:2]
    print(
        f"[smartcomplete-npu] Listening on http://{bound_host}:{bound_port} "
        f"(device={backend.active_device}, model={backend.model_name})",
        flush=True,
    )
    try:
        server.serve_forever()
    finally:
        backend.stop()
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
