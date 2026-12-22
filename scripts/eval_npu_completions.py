#!/usr/bin/env python3
"""60-prompt synthetic EN/ES evaluation suite for the SmartComplete NPU server.

Categories:
  - bare_en (20): short English prompts without prior context
  - bare_es (20): short Spanish prompts without prior context
  - ctx_en  (7):  multi-sentence English prompts simulating RollingContextBuffer
  - ctx_es  (7):  multi-sentence Spanish prompts simulating RollingContextBuffer
  - neg     (6):  gibberish/noisy prompts that should be silenced by confidence gating
"""

from __future__ import annotations

import argparse
import json
import statistics
import time
import urllib.request
from typing import Any

from npu_autocomplete_server import detect_language_hint, passes_language_filter

OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))

# (category, expected_lang, prompt)
PROMPTS: list[tuple[str, str, str]] = [
    # 20 bare English prompts
    ("bare_en", "en", "I will see you "),
    ("bare_en", "en", "Thank you so much for "),
    ("bare_en", "en", "Looking forward to "),
    ("bare_en", "en", "Let me know if you "),
    ("bare_en", "en", "Please send me the "),
    ("bare_en", "en", "Could you check the "),
    ("bare_en", "en", "I'm running a bit "),
    ("bare_en", "en", "We can schedule a "),
    ("bare_en", "en", "Have a great "),
    ("bare_en", "en", "Sorry for the late "),
    ("bare_en", "en", "Just wanted to "),
    ("bare_en", "en", "That sounds like a "),
    ("bare_en", "en", "Can we move our "),
    ("bare_en", "en", "Thanks again for your "),
    ("bare_en", "en", "I'll get back to "),
    ("bare_en", "en", "Right now I'm working "),
    ("bare_en", "en", "This looks really "),
    ("bare_en", "en", "Do you have time "),
    ("bare_en", "en", "It would be helpful "),
    ("bare_en", "en", "Talk to you "),
    # 20 bare Spanish prompts
    ("bare_es", "es", "Nos vemos "),
    ("bare_es", "es", "Muchas gracias por "),
    ("bare_es", "es", "Buenos días, ¿cómo "),
    ("bare_es", "es", "Avísame si necesitas "),
    ("bare_es", "es", "Te mando el "),
    ("bare_es", "es", "Podemos hablar más "),
    ("bare_es", "es", "Estoy saliendo de "),
    ("bare_es", "es", "Qué bueno que "),
    ("bare_es", "es", "Lo siento por la "),
    ("bare_es", "es", "Cuando tengas tiempo "),
    ("bare_es", "es", "Me parece una "),
    ("bare_es", "es", "Voy a revisar "),
    ("bare_es", "es", "Gracias de nuevo "),
    ("bare_es", "es", "Hoy tengo una "),
    ("bare_es", "es", "Si quieres podemos "),
    ("bare_es", "es", "Por favor confirma "),
    ("bare_es", "es", "Un abrazo y "),
    ("bare_es", "es", "Todo salió muy "),
    ("bare_es", "es", "Estoy trabajando en "),
    ("bare_es", "es", "Hablamos pronto, "),
    # 7 multi-sentence conversational English prompts (RollingContextBuffer simulation)
    ("ctx_en", "en", "Hey, thanks for the quick update. I will see you "),
    ("ctx_en", "en", "Sorry I missed your call earlier. Let me know if you "),
    ("ctx_en", "en", "The draft looks clean and ready to share. Please send me the "),
    ("ctx_en", "en", "Traffic is pretty heavy on the highway. I'm running a bit "),
    ("ctx_en", "en", "We finished reviewing the roadmap today. We can schedule a "),
    ("ctx_en", "en", "I really appreciate your help with this bug. Thanks again for your "),
    ("ctx_en", "en", "Hope your week is off to a smooth start. Have a great "),
    # 7 multi-sentence conversational Spanish prompts (RollingContextBuffer simulation)
    ("ctx_es", "es", "Hola, ya revisé el documento y todo se ve bien. Nos vemos "),
    ("ctx_es", "es", "Acabo de terminar la reunión con el equipo. Te mando el "),
    ("ctx_es", "es", "Perdón por la demora en contestar. Cuando tengas tiempo "),
    ("ctx_es", "es", "Me encantó la presentación de ayer. Muchas gracias por "),
    ("ctx_es", "es", "Ya voy en camino a la oficina. Avísame si necesitas "),
    ("ctx_es", "es", "El proyecto avanza muy rápido esta semana. Estoy trabajando en "),
    ("ctx_es", "es", "Quedamos pendientes para el lunes. Si quieres podemos "),
    # 6 negative/noisy prompts that should be silenced
    ("neg", "neg", "xqzv blorp "),
    ("neg", "neg", "asdfgh "),
    ("neg", "neg", "12345 67890 "),
    ("neg", "neg", "qwrtyp zxcvb "),
    ("neg", "neg", "foobarbaz quux "),
    ("neg", "neg", "999--000 "),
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
    parser = argparse.ArgumentParser(description="Evaluate SmartComplete NPU server (60 prompts)")
    parser.add_argument("--url", default="http://127.0.0.1:11439/v1/completions")
    parser.add_argument("--max-tokens", type=int, default=4)
    args = parser.parse_args()

    latencies: list[float] = []
    confs_pos: list[float] = []
    confs_neg: list[float] = []
    cat_stats: dict[str, list[int]] = {}  # cat -> [answered, total]
    filtered_reasons: dict[str, int] = {}
    wrong_lang = 0

    for cat, expected_lang, prompt in PROMPTS:
        data, dt = query(args.url, prompt, args.max_tokens)
        latencies.append(dt)
        text = data["choices"][0]["text"]
        conf = data.get("confidence")
        reason = data.get("filtered_reason")
        if isinstance(conf, (int, float)):
            if cat == "neg":
                confs_neg.append(float(conf))
            else:
                confs_pos.append(float(conf))

        slot = cat_stats.setdefault(cat, [0, 0])
        slot[1] += 1
        if text.strip():
            slot[0] += 1
            status = "ok"
            if expected_lang in ("en", "es") and detect_language_hint(prompt) == expected_lang:
                if not passes_language_filter(prompt, text, conf if isinstance(conf, float) else None):
                    wrong_lang += 1
                    status = "DRIFT"
        else:
            key = reason or "empty"
            filtered_reasons[key] = filtered_reasons.get(key, 0) + 1
            status = f"filtered:{key}"

        conf_s = f"{conf:.2f}" if isinstance(conf, (int, float)) else " n/a"
        label = prompt if len(prompt) <= 44 else "…" + prompt[-43:]
        print(f"  [{cat:7s}] {dt:6.1f} ms | c={conf_s} | {status:23s} | {label!r} -> {text!r}")

    latencies.sort()
    p50 = statistics.median(latencies)
    p95 = latencies[min(len(latencies) - 1, int(len(latencies) * 0.95))]
    pos_ans = sum(v[0] for k, v in cat_stats.items() if k != "neg")
    pos_tot = sum(v[1] for k, v in cat_stats.items() if k != "neg")
    neg_ans, neg_tot = cat_stats.get("neg", [0, 0])

    print("\n=== Summary (60 prompts) ===")
    for cat, (ans, tot) in cat_stats.items():
        if cat == "neg":
            print(f"  {cat:8s}: silenced {tot - ans}/{tot} ({(tot - ans)*100/max(1, tot):.1f}%)")
        else:
            print(f"  {cat:8s}: answered {ans}/{tot} ({ans*100/max(1, tot):.1f}%)")
    print(f"Positive answered: {pos_ans}/{pos_tot} ({pos_ans*100/max(1, pos_tot):.1f}%) | Negative silenced: {neg_tot - neg_ans}/{neg_tot} ({(neg_tot - neg_ans)*100/max(1, neg_tot):.1f}%) | Wrong-lang drift: {wrong_lang}")
    print(f"Latency: p50={p50:.1f} ms, p95={p95:.1f} ms")
    if confs_pos:
        print(f"Pos confidence: min={min(confs_pos):.3f}, median={statistics.median(confs_pos):.3f}, max={max(confs_pos):.3f}")
    if confs_neg:
        print(f"Neg confidence: min={min(confs_neg):.3f}, median={statistics.median(confs_neg):.3f}, max={max(confs_neg):.3f}")
    if filtered_reasons:
        print(f"Filtered reasons: {filtered_reasons}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
