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
import math
import os
import re
import signal
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any


DEFAULT_MODEL_NAME = "llama-3.2-1b-base-npu-ov"
DEFAULT_MODEL_DIR = str(
    Path.home() / ".local" / "share" / "smartcomplete" / "models" / "llama-3.2-1b-base-npu-ov"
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


_DANGLING_TAIL = {
    "and", "or", "but", "the", "a", "an", "of", "to", "in", "for", "with",
    "que", "de", "y", "o", "en", "con", "por", "para", "el", "la", "un", "una", "sobre",
}
_THIRD_LANG_CHARS = set("àâçèêëîïôùûãõ")
_THIRD_LANG_WORDS = {"acordo", "obrigado", "obrigada", "merci", "bonjour", "avec", "pour", "vous", "dans"}
_GARBAGE_SYMBOLS = re.compile(r"[;#@\\|<>{}\[\]=+_~`^*]")


def _trim_raw_continuation(raw: str, prompt: str, max_words: int = 3) -> str:
    """Trim base-model raw output to 1-3 clean words, dropping dangling tail connectors."""
    text = raw.lstrip(" ,")
    for stop in ("\n", ".", "!", "?", ","):
        idx = text.find(stop)
        if idx != -1:
            text = text[:idx]
    cleaned = _clean_continuation(text, prompt)
    words = cleaned.strip().split()[:max_words]
    while len(words) >= 2 and words[-1].lower() in _DANGLING_TAIL:
        words.pop()
    return " ".join(words).strip()


def _is_garbage_completion(prompt: str, completion: str) -> bool:
    """Reject non-word/symbol noise or continuations to non-alphabetic gibberish."""
    s = completion.strip()
    if not s:
        return True
    if _GARBAGE_SYMBOLS.search(s):
        return True
    if not any(ch.isalpha() for ch in s):
        return True
    # Reject keyboard-mash/symbol-only outputs when the prompt itself lacks words.
    tail_tokens = prompt.strip().split()[-2:]
    if tail_tokens and not any(any(ch.isalpha() for ch in t) for t in tail_tokens):
        return True
    return False


def _mock_complete(prompt: str) -> tuple[str, float]:
    low = prompt.lower().strip()
    if "__low_conf__" in low:
        return " maybe something", 0.05
    if "__wrong_lang_es__" in low:
        return " the quick brown", 0.45
    if "__wrong_lang_en__" in low:
        return " mañana temprano", 0.45
    if "__third_lang__" in low:
        return " à l'Université", 0.45
    if "__garbage__" in low:
        return "jkl;#", 0.45
    if "__dangling__" in low:
        return "buena idea que", 0.45
    if "__chatty__" in low:
        return "It seems like you're excited", 0.60
    if any(tok in low for tok in ("mañana", "manana", "hola", "gracias", "buenos", "vamos", "estás", "como")):
        if low.endswith("buenos"):
            return " días amigos", 0.72
        if low.endswith("muchas"):
            return " gracias por", 0.78
        return " mañana temprano", 0.68
    if low.endswith("see you"):
        return " tomorrow morning", 0.74
    if low.endswith("looking forward"):
        return " to hearing from", 0.71
    if low.endswith("thank you"):
        return " for your help", 0.76
    return " right now", 0.65


_WORD_RE = re.compile(r"[a-záéíóúüñ']+", re.IGNORECASE)
_ES_CHARS = set("áéíóúüñ¿¡")
_ES_STOPWORDS = {
    "el", "la", "los", "las", "de", "del", "en", "por", "para", "que", "qué", "con",
    "una", "un", "es", "está", "estás", "estoy", "nos", "vemos", "gracias", "buenos",
    "buenas", "mañana", "también", "pero", "porque", "como", "cómo", "hola", "muy",
    "todo", "vamos", "quiero", "necesito", "muchas", "mucho", "avísame", "si", "tengo",
    "puedo",
}
_ES_STRONG = {
    "hola", "gracias", "buenos", "buenas", "mañana", "también", "vamos", "estoy",
    "estás", "avísame", "muchas", "porque",
}
_EN_STOPWORDS = {
    "the", "and", "with", "for", "you", "your", "that", "this", "have", "will", "would",
    "could", "should", "from", "they", "them", "what", "when", "where", "thank", "thanks",
    "looking", "forward", "see", "please", "sorry", "just", "about", "into", "over",
    "after", "before", "because", "really", "maybe", "tomorrow", "hello",
}
_EN_STRONG = {
    "the", "thank", "thanks", "looking", "forward", "would", "could", "should",
    "tomorrow", "please", "sorry",
}
_EN_ONLY_OUT = {
    "the", "and", "with", "your", "would", "could", "should", "because", "about",
    "that", "this", "from", "they", "them", "have", "will", "you", "are", "for", "not", "but",
}
_ES_ONLY_OUT = {
    "gracias", "mañana", "también", "buenos", "buenas", "porque", "estás", "estoy",
    "vamos", "para", "pero", "los", "las", "una", "del",
}
_CHATTY_PREFIXES = (
    "it seems", "i'm sorry", "i cannot", "as an ai", "no hay problema", "claro, aquí",
    "sure, here", "here's ", "here is ",
)


def detect_language_hint(text: str) -> str:
    """Lightweight trailing-context language detector ('en', 'es', or 'ambiguous')."""
    words = [w.lower() for w in _WORD_RE.findall(text)][-8:]
    if not words:
        return "ambiguous"
    has_es_char = any(ch in _ES_CHARS for w in words for ch in w)
    es_hits = sum(1 for w in words if w in _ES_STOPWORDS)
    en_hits = sum(1 for w in words if w in _EN_STOPWORDS)
    es_strong = any(w in _ES_STRONG for w in words)
    en_strong = any(w in _EN_STRONG for w in words)

    if (has_es_char or es_hits >= 2 or es_strong) and en_hits <= es_hits:
        return "es"
    if (en_hits >= 2 or en_strong) and es_hits <= en_hits and not has_es_char:
        return "en"
    if es_hits > en_hits:
        return "es"
    if en_hits > es_hits:
        return "en"
    return "ambiguous"


def _is_chatty_meta(completion: str) -> bool:
    low = completion.strip().lower()
    return any(low.startswith(p) for p in _CHATTY_PREFIXES)


def passes_language_filter(prompt: str, completion: str, confidence: float | None) -> bool:
    if not completion.strip():
        return True
    if confidence is not None and confidence >= 0.75:
        return True
    lang = detect_language_hint(prompt)
    if lang == "ambiguous":
        return True
    out_words = [w.lower() for w in _WORD_RE.findall(completion)]
    if not out_words:
        return True
    low_comp = completion.lower()
    if any(ch in _THIRD_LANG_CHARS for ch in low_comp):
        return False
    if "l'" in low_comp or "d'" in low_comp:
        return False
    if any(w in _THIRD_LANG_WORDS for w in out_words):
        return False
    has_es_char = any(ch in _ES_CHARS for w in out_words for ch in w)
    if lang == "es":
        has_en_only = any(w in _EN_ONLY_OUT for w in out_words)
        has_es_marker = has_es_char or any(w in _ES_STOPWORDS for w in out_words)
        if has_en_only and not has_es_marker:
            return False
    elif lang == "en":
        has_es_only = has_es_char or any(w in _ES_ONLY_OUT for w in out_words)
        if has_es_only:
            return False
    return True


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
        repetition_penalty: float = 1.0,
    ) -> tuple[str, float | None]:
        cfg = self._ov_genai.GenerationConfig()
        cfg.max_new_tokens = int(max_tokens)
        do_sample = temperature > 0.0
        cfg.do_sample = do_sample
        if do_sample:
            cfg.temperature = float(temperature)
        if repetition_penalty != 1.0 and hasattr(cfg, "repetition_penalty"):
            cfg.repetition_penalty = float(repetition_penalty)
        if hasattr(cfg, "apply_chat_template"):
            cfg.apply_chat_template = apply_chat_template
        if hasattr(cfg, "logprobs"):
            cfg.logprobs = 1
        res = pipe.generate([prompt], cfg)
        text = str(res.texts[0]) if getattr(res, "texts", None) else str(res)
        conf: float | None = None
        scores = getattr(res, "scores", None)
        if scores:
            n_tok = 0
            try:
                tok = pipe.get_tokenizer()
                enc = tok.encode(text, add_special_tokens=False)
                ids = enc.input_ids
                shape = getattr(ids, "shape", None)
                if shape is not None:
                    n_tok = int(shape[-1])
                elif hasattr(ids, "data"):
                    n_tok = len(list(ids.data[0]))
            except Exception:  # noqa: BLE001
                n_tok = 0
            if n_tok <= 0:
                n_tok = max(1, len(text.split()) + 1)
            conf = max(0.0, min(1.0, math.exp(float(scores[0]) / n_tok)))
        return text, conf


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
        repetition_penalty: float = 1.0,
    ) -> tuple[str, float | None]:
        del apply_chat_template, repetition_penalty  # C API wrapper uses default behavior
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
            return buf.value.decode("utf-8", errors="replace"), None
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
        min_confidence: float = 0.15,
        language_filter: bool = True,
        prompt_mode: str = "raw",
        max_completion_tokens: int = 4,
        repetition_penalty: float = 1.05,
    ) -> None:
        self.model_dir = model_dir
        self.model_name = model_name
        self.requested_device = device.upper()
        self.active_device = "MOCK" if mock else self.requested_device
        self.backend_impl = "mock" if mock else "uninitialized"
        self.cache_dir = cache_dir
        self.idle_unload_seconds = max(0, idle_unload_seconds)
        self.mock = mock
        self.min_confidence = max(0.0, min(1.0, float(min_confidence)))
        self.language_filter = bool(language_filter)
        self.prompt_mode = prompt_mode
        self.max_completion_tokens = max(0, int(max_completion_tokens))
        self.repetition_penalty = float(repetition_penalty)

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
        repetition_penalty: float = 1.0,
    ) -> tuple[str, float | None]:
        with self._lock:
            self._ensure_loaded_locked()
            self._last_used = time.monotonic()
            assert self._ov is not None and self._pipe is not None
            result, conf = self._ov.generate(
                self._pipe,
                prompt=prompt,
                max_tokens=max_tokens,
                temperature=temperature,
                apply_chat_template=apply_chat_template,
                repetition_penalty=repetition_penalty,
            )
            return self._apply_stops(result, stops), conf

    def _filter_completion(
        self,
        prompt: str,
        text: str,
        conf: float | None,
    ) -> tuple[str, str | None]:
        if not text.strip():
            return "", None
        if _is_chatty_meta(text):
            return "", "chatty_meta"
        if _is_garbage_completion(prompt, text):
            return "", "garbage_output"
        if self.min_confidence > 0.0 and conf is not None and conf < self.min_confidence:
            return "", "low_confidence"
        if self.language_filter and not passes_language_filter(prompt, text, conf):
            return "", "language_mismatch"
        return text, None

    def complete(
        self,
        prompt: str,
        max_tokens: int,
        temperature: float,
        stops: list[str] | None,
    ) -> tuple[str, float | None, str | None]:
        max_tokens = max(1, min(int(max_tokens), 256))
        if self.max_completion_tokens > 0:
            max_tokens = min(max_tokens, self.max_completion_tokens)
        if self.mock:
            raw, conf = _mock_complete(prompt)
            text = _trim_raw_continuation(self._apply_stops(raw, stops), prompt, max_words=3)
            if not text.strip():
                return "", conf, None
            filtered, reason = self._filter_completion(prompt, text, conf)
            return filtered, conf, reason

        if self.prompt_mode == "raw":
            raw, conf = self._raw_generate(
                prompt.rstrip(),
                max_tokens=max_tokens,
                temperature=temperature,
                stops=stops,
                apply_chat_template=False,
                repetition_penalty=self.repetition_penalty,
            )
            cleaned = _trim_raw_continuation(raw, prompt, max_words=3)
        else:
            wrapped = _wrap_continuation_prompt(prompt)
            raw, conf = self._raw_generate(
                wrapped,
                max_tokens=max_tokens,
                temperature=temperature,
                stops=stops,
                apply_chat_template=True,
                repetition_penalty=self.repetition_penalty,
            )
            cleaned = _clean_continuation(raw, prompt)
        filtered, reason = self._filter_completion(prompt, cleaned, conf)
        return filtered, conf, reason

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
        text, _ = self._raw_generate(
            prompt,
            max_tokens=max_tokens,
            temperature=temperature,
            stops=["\nUser:"],
            apply_chat_template=True,
        )
        return text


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
                        "min_confidence": backend.min_confidence,
                        "language_filter": backend.language_filter,
                        "prompt_mode": backend.prompt_mode,
                        "max_completion_tokens": backend.max_completion_tokens,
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

                    text, conf, reason = backend.complete(
                        prompt, max_tokens=max_tokens, temperature=temperature, stops=stops
                    )
                    resp_obj: dict[str, Any] = {
                        "id": f"cmpl-sc-{now}",
                        "object": "text_completion",
                        "created": now,
                        "model": backend.model_name,
                        "choices": [{"index": 0, "text": text, "finish_reason": "stop"}],
                    }
                    if conf is not None:
                        resp_obj["confidence"] = round(conf, 3)
                    if reason is not None:
                        resp_obj["filtered_reason"] = reason
                    self._send_json(200, resp_obj)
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
        "--min-confidence",
        type=float,
        default=float(os.environ.get("SMARTCOMPLETE_NPU_MIN_CONFIDENCE", "0.15")),
        help="Drop completions below this approx. per-token confidence (0.0 disables).",
    )
    parser.add_argument(
        "--language-filter",
        default=os.environ.get("SMARTCOMPLETE_NPU_LANGUAGE_FILTER", "on"),
        choices=["on", "off"],
        help="Reject obvious EN/ES language drift on clear prompts.",
    )
    parser.add_argument(
        "--prompt-mode",
        default=os.environ.get("SMARTCOMPLETE_NPU_PROMPT_MODE", "raw"),
        choices=["instruct", "raw"],
        help="Use 'raw' (for base models) or 'instruct' wrapper (for -Instruct models).",
    )
    parser.add_argument(
        "--max-completion-tokens",
        type=int,
        default=int(os.environ.get("SMARTCOMPLETE_NPU_MAX_COMPLETION_TOKENS", "4")),
        help="Cap /v1/completions max_tokens for snappy latency (0 = caller controls).",
    )
    parser.add_argument(
        "--repetition-penalty",
        type=float,
        default=float(os.environ.get("SMARTCOMPLETE_NPU_REPETITION_PENALTY", "1.05")),
        help="Repetition penalty applied during /v1/completions.",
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
        min_confidence=args.min_confidence,
        language_filter=(args.language_filter == "on"),
        prompt_mode=args.prompt_mode,
        max_completion_tokens=args.max_completion_tokens,
        repetition_penalty=args.repetition_penalty,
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
