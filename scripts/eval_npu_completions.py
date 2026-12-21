#!/usr/bin/env python3
"""40-prompt synthetic EN/ES evaluation suite for the SmartComplete NPU server."""

from __future__ import annotations

import argparse
import json
import statistics
import time
import urllib.request
from typing import Any

from npu_autocomplete_server import detect_language_hint, passes_language_filter

OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))

PROMPTS: list[tuple[str, str]] = [
    # 20 synthetic English prompts
    ("en", "I will see you "),
    ("en", "Thank you so much for "),
    ("en", "Looking forward to "),
    ("en", "Let me know if you "),
    ("en", "Please send me the "),
    ("en", "Could you check the "),
    ("en", "I'm running a bit "),
    ("en", "We can schedule a "),
    ("en", "Have a great "),
    ("en", "Sorry for the late "),
    ("en", "Just wanted to "),
    ("en", "That sounds like a "),
    ("en", "Can we move our "),
    ("en", "Thanks again for your "),
    ("en", "I'll get back to "),
    ("en", "Right now I'm working "),
    ("en", "This looks really "),
    ("en", "Do you have time "),
    ("en", "It would be helpful "),
    ("en", "Talk to you "),
    # 20 synthetic Spanish prompts
    ("es", "Nos vemos "),
    ("es", "Muchas gracias por "),
    ("es", "Buenos días, ¿cómo "),
    ("es", "Avísame si necesitas "),
    ("es", "Te mando el "),
    ("es", "Podemos hablar más "),
    ("es", "Estoy saliendo de "),
    ("es", "Qué bueno que "),
    ("es", "Lo siento por la "),
    ("es", "Cuando tengas tiempo "),
    ("es", "Me parece una "),
    ("es", "Voy a revisar "),
    ("es", "Gracias de nuevo "),
    ("es", "Hoy tengo una "),
    ("es", "Si quieres podemos "),
    ("es", "Por favor confirma "),
    ("es", "Un abrazo y "),
    ("es", "Todo salió muy "),
    ("es", "Estoy trabajando en "),
    ("es", "Hablamos pronto, "),
]


def query(url: str, prompt: str, max_tokens: int) -> tuple[dict[str, Any], float]:
    body = json.dumps(
        {"prompt": prompt, "max_tokens": max_tokens, "temperature": 0.0, "stop": ["\n", "."]}
    ).encode("utf-8")
    req = urllib.request.Request(url, data=body, headers={"Content-Type": "application/json"})
    t0 = time.perf_counter()
    with OPENER.open(req, timeout=15) as resp:
        data = json.loads(resp.read().decode("utf-8"))
    return data, (time.perf_counter() - t0) * 1000.0


def main() -> int:
    parser = argparse.ArgumentParser(description="Evaluate SmartComplete NPU server (EN/ES)")
    parser.add_argument("--url", default="http://127.0.0.1:11439/v1/completions")
    parser.add_argument("--max-tokens", type=int, default=10)
    args = parser.parse_args()

    latencies: list[float] = []
    confs: list[float] = []
    answered = 0
    filtered_reasons: dict[str, int] = {}
    wrong_lang = 0

    for expected_lang, prompt in PROMPTS:
        data, dt = query(args.url, prompt, args.max_tokens)
        latencies.append(dt)
        text = data["choices"][0]["text"]
        conf = data.get("confidence")
        reason = data.get("filtered_reason")
        if isinstance(conf, (int, float)):
            confs.append(float(conf))

        if text.strip():
            answered += 1
            status = "ok"
            if detect_language_hint(prompt) == expected_lang and not passes_language_filter(
                prompt, text, conf if isinstance(conf, float) else None
            ):
                wrong_lang += 1
                status = "DRIFT"
        else:
            key = reason or "empty"
            filtered_reasons[key] = filtered_reasons.get(key, 0) + 1
            status = f"filtered:{key}"

        conf_s = f"{conf:.2f}" if isinstance(conf, (int, float)) else " n/a"
        print(f"  [{expected_lang}] {dt:6.1f} ms | c={conf_s} | {status:20s} | {prompt!r} -> {text!r}")

    latencies.sort()
    p50 = statistics.median(latencies)
    p95 = latencies[min(len(latencies) - 1, int(len(latencies) * 0.95))]
    print("\n=== Summary ===")
    print(f"Prompts: {len(PROMPTS)} | Answered: {answered} ({answered*100/len(PROMPTS):.1f}%) | Wrong-lang drift: {wrong_lang}")
    print(f"Latency: p50={p50:.1f} ms, p95={p95:.1f} ms")
    if confs:
        print(
            f"Confidence: min={min(confs):.3f}, median={statistics.median(confs):.3f}, max={max(confs):.3f}"
        )
    if filtered_reasons:
        print(f"Filtered reasons: {filtered_reasons}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
