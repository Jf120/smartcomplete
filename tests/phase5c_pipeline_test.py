#!/usr/bin/env python3
"""Smoke test for Phase 5C LoRA training & export pipeline (no GPU/PyTorch needed)."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    train_script = root / "scripts" / "train_lora.py"
    export_script = root / "scripts" / "export_lora_npu.sh"

    # Syntax-check export shell script.
    res = subprocess.run(["bash", "-n", str(export_script)], capture_output=True, text=True)
    assert res.returncode == 0, f"bash -n failed: {res.stderr}"

    with tempfile.TemporaryDirectory(prefix="smartcomplete-5c-") as td:
        tmp = Path(td)
        corpus = tmp / "corpus.jsonl"
        extra = tmp / "notes.txt"

        rows = [
            {"text": "I will see you tomorrow morning at the office."},
            {"text": "Muchas gracias por tu tiempo y ayuda con esto."},
            {"text": "Duplicate line should only count once overall."},
            {"text": "Duplicate line should only count once overall."},
            {"text": "Contact me at test@example.com right away."},  # PII -> drop
            {"text": "Visit https://example.com/private for notes."},  # URL -> drop
            {"text": "Short one"},  # too short -> drop
        ]
        corpus.write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")
        extra.write_text(
            "# Heading ignored\n"
            "We should schedule a quick follow up call tomorrow.\n"
            "Token sk-1234567890abcdefghijklmnop must be ignored.\n"
            "Nos vemos el lunes para revisar el proyecto.\n",
            encoding="utf-8",
        )

        # Dry run with --min-samples 5 -> READY (5 clean lines: 3 from corpus + 2 from extra).
        proc = subprocess.run(
            [
                sys.executable,
                str(train_script),
                "--corpus",
                str(corpus),
                "--import-text",
                str(extra),
                "--min-samples",
                "5",
                "--dry-run",
            ],
            capture_output=True,
            text=True,
        )
        assert proc.returncode == 0, f"dry-run failed: {proc.stderr}\n{proc.stdout}"
        out = proc.stdout
        assert "Samples: 5 clean" in out, out
        assert "en=3, es=2" in out, out
        assert "Readiness: READY" in out, out

        # Without --dry-run and below --min-samples -> fails cleanly with exit 2.
        proc2 = subprocess.run(
            [
                sys.executable,
                str(train_script),
                "--corpus",
                str(corpus),
                "--min-samples",
                "100",
            ],
            capture_output=True,
            text=True,
        )
        assert proc2.returncode == 2, f"expected exit 2, got {proc2.returncode}: {proc2.stderr}"

    print("Phase 5C pipeline test passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
