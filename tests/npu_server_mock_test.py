#!/usr/bin/env python3
"""Smoke test for scripts/npu_autocomplete_server.py in --mock mode."""

import json
import subprocess
import sys
import time
import urllib.request
from pathlib import Path


# Bypass http_proxy env vars for localhost loopback checks (e.g. sandboxed CI).
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def wait_health(port: int, timeout: float = 5.0) -> dict:
    deadline = time.monotonic() + timeout
    last_err = None
    while time.monotonic() < deadline:
        try:
            with OPENER.open(f"http://127.0.0.1:{port}/health", timeout=1) as resp:
                return json.loads(resp.read().decode("utf-8"))
        except Exception as exc:  # noqa: BLE001
            last_err = exc
            time.sleep(0.05)
    raise AssertionError(f"Server did not become healthy on port {port}: {last_err}")


def main() -> int:
    server_script = Path(__file__).resolve().parent.parent / "scripts" / "npu_autocomplete_server.py"
    port = 18439
    proc = subprocess.Popen(
        [sys.executable, str(server_script), "--host", "127.0.0.1", "--port", str(port), "--mock"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        health = wait_health(port)
        assert health["status"] == "ok", health
        assert health["device"] == "MOCK", health
        assert "min_confidence" in health, health
        assert health["language_filter"] is True, health
        assert health["prompt_mode"] == "raw", health
        assert health["max_completion_tokens"] == 4, health

        with OPENER.open(f"http://127.0.0.1:{port}/v1/models", timeout=2) as resp:
            models = json.loads(resp.read().decode("utf-8"))
        assert models["object"] == "list" and len(models["data"]) == 1, models

        def post_cmpl(prompt: str) -> dict:
            r = urllib.request.Request(
                f"http://127.0.0.1:{port}/v1/completions",
                data=json.dumps({"prompt": prompt, "max_tokens": 8}).encode("utf-8"),
                headers={"Content-Type": "application/json"},
            )
            with OPENER.open(r, timeout=2) as resp:
                return json.loads(resp.read().decode("utf-8"))

        cmpl = post_cmpl("I will see you")
        assert cmpl["choices"][0]["text"].strip() == "tomorrow morning", cmpl
        assert cmpl.get("confidence", 0.0) >= 0.5, cmpl

        es_cmpl = post_cmpl("Buenos")
        assert "días" in es_cmpl["choices"][0]["text"], es_cmpl

        # Phase 5B-1: confidence gating, language filter, and chatty meta filter.
        low = post_cmpl("I will see you __low_conf__")
        assert low["choices"][0]["text"] == "", low
        assert low.get("filtered_reason") == "low_confidence", low

        drift_es = post_cmpl("Muchas gracias por __wrong_lang_es__")
        assert drift_es["choices"][0]["text"] == "", drift_es
        assert drift_es.get("filtered_reason") == "language_mismatch", drift_es

        drift_en = post_cmpl("Thank you so much for __wrong_lang_en__")
        assert drift_en["choices"][0]["text"] == "", drift_en
        assert drift_en.get("filtered_reason") == "language_mismatch", drift_en

        chatty = post_cmpl("I will see you __chatty__")
        assert chatty["choices"][0]["text"] == "", chatty
        assert chatty.get("filtered_reason") == "chatty_meta", chatty

        third = post_cmpl("Nos vemos __third_lang__")
        assert third["choices"][0]["text"] == "", third
        assert third.get("filtered_reason") == "language_mismatch", third

        garbage = post_cmpl("asdfgh __garbage__")
        assert garbage["choices"][0]["text"] == "", garbage
        assert garbage.get("filtered_reason") == "garbage_output", garbage

        dangling = post_cmpl("Me parece una __dangling__")
        assert dangling["choices"][0]["text"] == "buena idea", dangling

        chat_req = urllib.request.Request(
            f"http://127.0.0.1:{port}/v1/chat/completions",
            data=json.dumps({"messages": [{"role": "user", "content": "Hello"}]}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
        )
        with OPENER.open(chat_req, timeout=2) as resp:
            chat = json.loads(resp.read().decode("utf-8"))
        assert chat["choices"][0]["message"]["role"] == "assistant", chat
        print("NPU mock server smoke test passed.")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=3)


if __name__ == "__main__":
    raise SystemExit(main())
