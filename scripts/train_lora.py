#!/usr/bin/env python3
"""Local LoRA fine-tuning & merge script for SmartComplete (Phase 5C).

Reads opt-in local JSONL sentences (~/.local/share/smartcomplete/training/corpus.jsonl)
and optional plain-text/Markdown files (--import-text), runs a second PII/secret scrub
pass, checks dataset readiness (--dry-run), and optionally fine-tunes + merges a LoRA
adapter into unsloth/Llama-3.2-1B for OpenVINO symmetric INT4 export to Intel NPU 4.

Never commit corpus.jsonl, LoRA adapters, or merged personal checkpoints to Git.
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import sys
from pathlib import Path

DEFAULT_CORPUS = str(
    Path.home() / ".local" / "share" / "smartcomplete" / "training" / "corpus.jsonl"
)
DEFAULT_OUTPUT = "/tmp/llama-3.2-1b-personal-merged"

_BLOCKED_SUBSTRINGS = (
    "http://", "https://", "www.", ".com/", ".org/", ".net/",
    "/home/", "/usr/", "/etc/", "~/",
    "sk-", "ghp_", "gho_", "aiza", "bearer ", "xoxb-", "akia",
)
_DIGIT_RUN_RE = re.compile(r"\d{4,}")
_ES_CHARS = set("áéíóúüñ¿¡")
_ES_WORDS = {
    "el", "la", "los", "las", "de", "del", "en", "por", "para", "que", "qué",
    "con", "una", "es", "está", "estás", "estoy", "nos", "vemos", "gracias",
    "buenos", "buenas", "mañana", "también", "pero", "porque", "hola", "muy",
    "todo", "vamos", "quiero", "necesito", "muchas", "si", "tengo", "puedo",
}
_EN_WORDS = {
    "the", "and", "with", "for", "you", "your", "that", "this", "have", "will",
    "would", "could", "should", "from", "they", "them", "what", "when", "where",
    "thank", "thanks", "looking", "forward", "please", "sorry", "just", "about",
}
_SENT_SPLIT_RE = re.compile(r"(?<=[.!?])\s+|\n+")


def scrub_and_validate(raw: str) -> str | None:
    """Mirror of C++ CorpusCollector::scrub_and_validate() as a second safety net."""
    if any(ord(c) < 0x20 and c not in (" ", "\t") or ord(c) == 0x7F for c in raw):
        return None
    s = re.sub(r"[ \t]+", " ", raw).strip()
    if len(s) < 20:
        return None
    tokens = s.split()
    alpha_words = sum(1 for t in tokens if sum(1 for ch in t if ch.isalpha()) >= 2 or (len(t) == 1 and t.isalpha()))
    if alpha_words < 4:
        return None
    if "@" in s:
        return None
    low = s.lower()
    if any(needle in low for needle in _BLOCKED_SUBSTRINGS):
        return None
    if _DIGIT_RUN_RE.search(s):
        return None
    for t in tokens:
        if len(t) >= 24 and any(ch.isalpha() for ch in t) and any(ch.isdigit() for ch in t):
            return None
    return s


def classify_lang(text: str) -> str:
    low = text.lower()
    words = re.findall(r"[a-záéíóúüñ']+", low)
    es_hits = sum(1 for w in words if w in _ES_WORDS) + (2 if any(ch in _ES_CHARS for ch in low) else 0)
    en_hits = sum(1 for w in words if w in _EN_WORDS)
    if es_hits > en_hits:
        return "es"
    if en_hits > es_hits:
        return "en"
    return "mixed"


def load_samples(corpus_path: Path, import_paths: list[Path]) -> tuple[list[str], int]:
    samples: list[str] = []
    seen: set[str] = set()
    rejected = 0

    def absorb(raw: str) -> None:
        nonlocal rejected
        cleaned = scrub_and_validate(raw)
        if cleaned is None:
            if raw.strip():
                rejected += 1
            return
        key = cleaned.lower()
        if key in seen:
            return
        seen.add(key)
        samples.append(cleaned)

    if corpus_path.is_file():
        with corpus_path.open(encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    obj = json.loads(line)
                    if isinstance(obj, dict) and isinstance(obj.get("text"), str):
                        absorb(obj["text"])
                except json.JSONDecodeError:
                    rejected += 1

    for path in import_paths:
        if not path.is_file():
            continue
        raw_text = path.read_text(encoding="utf-8", errors="replace")
        for chunk in _SENT_SPLIT_RE.split(raw_text):
            chunk = chunk.strip()
            # Skip markdown headings/code fences/table rows.
            if not chunk or chunk.startswith(("#", "```", "|", "---", ">")):
                continue
            absorb(chunk)

    return samples, rejected


def print_report(samples: list[str], rejected: int, min_samples: int) -> None:
    counts = {"en": 0, "es": 0, "mixed": 0}
    for s in samples:
        counts[classify_lang(s)] += 1
    avg_words = statistics.mean(len(s.split()) for s in samples) if samples else 0.0
    ready = len(samples) >= min_samples
    print(f"Samples: {len(samples)} clean (rejected/scrubbed: {rejected})")
    print(f"Languages: en={counts['en']}, es={counts['es']}, mixed={counts['mixed']}")
    print(f"Avg words/sentence: {avg_words:.1f}")
    print(f"Readiness: {'READY' if ready else 'NOT READY'} (min_samples={min_samples})")


def train_and_merge(
    samples: list[str],
    base_model: str,
    output_dir: Path,
    epochs: int,
    lr: float,
    rank: int,
    alpha: int,
    max_length: int,
    batch_size: int,
) -> None:
    import torch
    from peft import LoraConfig, get_peft_model
    from transformers import (
        AutoModelForCausalLM,
        AutoTokenizer,
        DataCollatorForLanguageModeling,
        Trainer,
        TrainingArguments,
    )

    device = "cuda" if torch.cuda.is_available() else "cpu"
    print(f"[train_lora] Loading {base_model} on {device}...")
    tokenizer = AutoTokenizer.from_pretrained(base_model)
    if tokenizer.pad_token is None:
        tokenizer.pad_token = tokenizer.eos_token

    dtype = torch.float16 if device == "cuda" else torch.float32
    model = AutoModelForCausalLM.from_pretrained(base_model, torch_dtype=dtype)

    lora_cfg = LoraConfig(
        r=rank,
        lora_alpha=alpha,
        target_modules=["q_proj", "k_proj", "v_proj", "o_proj"],
        lora_dropout=0.05,
        bias="none",
        task_type="CAUSAL_LM",
    )
    model = get_peft_model(model, lora_cfg)
    model.print_trainable_parameters()

    encodings = [
        tokenizer(
            s,
            truncation=True,
            max_length=max_length,
            padding=False,
        )
        for s in samples
    ]

    class ListDataset(torch.utils.data.Dataset):
        def __len__(self) -> int:
            return len(encodings)

        def __getitem__(self, idx: int) -> dict:
            return encodings[idx]

    out_tmp = output_dir.parent / (output_dir.name + "-trainer")
    args = TrainingArguments(
        output_dir=str(out_tmp),
        num_train_epochs=epochs,
        per_device_train_batch_size=batch_size,
        gradient_accumulation_steps=max(1, 8 // batch_size),
        learning_rate=lr,
        warmup_ratio=0.05,
        logging_steps=10,
        save_strategy="no",
        report_to=[],
        fp16=(device == "cuda"),
    )
    collator = DataCollatorForLanguageModeling(tokenizer=tokenizer, mlm=False)
    trainer = Trainer(
        model=model,
        args=args,
        train_dataset=ListDataset(),
        data_collator=collator,
    )
    trainer.train()

    print(f"[train_lora] Merging LoRA adapter into base weights -> {output_dir}")
    merged = model.merge_and_unload()
    output_dir.mkdir(parents=True, exist_ok=True)
    merged.save_pretrained(output_dir)
    tokenizer.save_pretrained(output_dir)
    print(f"[train_lora] Saved merged checkpoint to {output_dir}")


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="SmartComplete local LoRA fine-tuning (Phase 5C)")
    p.add_argument("--corpus", default=DEFAULT_CORPUS)
    p.add_argument("--import-text", action="append", default=[], help="Optional extra .txt/.md files")
    p.add_argument("--base-model", default="unsloth/Llama-3.2-1B")
    p.add_argument("--output-dir", default=DEFAULT_OUTPUT)
    p.add_argument("--min-samples", type=int, default=500)
    p.add_argument("--allow-small", action="store_true")
    p.add_argument("--epochs", type=int, default=2)
    p.add_argument("--lr", type=float, default=1.5e-4)
    p.add_argument("--rank", type=int, default=8)
    p.add_argument("--alpha", type=int, default=16)
    p.add_argument("--max-length", type=int, default=128)
    p.add_argument("--batch-size", type=int, default=2)
    p.add_argument("--dry-run", action="store_true", help="Inspect corpus stats without training")
    return p.parse_args()


def main() -> int:
    args = parse_args()
    samples, rejected = load_samples(
        Path(args.corpus).expanduser(),
        [Path(x).expanduser() for x in args.import_text],
    )
    print_report(samples, rejected, args.min_samples)

    if args.dry_run:
        return 0
    if len(samples) < args.min_samples and not args.allow_small:
        print(
            f"ERROR: Need at least {args.min_samples} clean samples (have {len(samples)}). "
            "Keep typing with collect_training_data=true, pass --import-text, or use --allow-small.",
            file=sys.stderr,
        )
        return 2

    train_and_merge(
        samples=samples,
        base_model=args.base_model,
        output_dir=Path(args.output_dir).expanduser(),
        epochs=args.epochs,
        lr=args.lr,
        rank=args.rank,
        alpha=args.alpha,
        max_length=args.max_length,
        batch_size=args.batch_size,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
