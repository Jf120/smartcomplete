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

        with OPENER.open(f"http://127.0.0.1:{port}/v1/models", timeout=2) as resp:
            models = json.loads(resp.read().decode("utf-8"))
        assert models["object"] == "list" and len(models["data"]) == 1, models

        req = urllib.request.Request(
            f"http://127.0.0.1:{port}/v1/completions",
            data=json.dumps({"prompt": "I will see you", "max_tokens": 8}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
        )
        with OPENER.open(req, timeout=2) as resp:
            cmpl = json.loads(resp.read().decode("utf-8"))
        assert cmpl["choices"][0]["text"].strip() == "tomorrow morning", cmpl

        es_req = urllib.request.Request(
            f"http://127.0.0.1:{port}/v1/completions",
            data=json.dumps({"prompt": "Buenos", "max_tokens": 8}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
        )
        with OPENER.open(es_req, timeout=2) as resp:
            es_cmpl = json.loads(resp.read().decode("utf-8"))
        assert "días" in es_cmpl["choices"][0]["text"], es_cmpl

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
