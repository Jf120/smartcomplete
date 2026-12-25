# 2026-12-24 — Phase 5C: Opt-In PII-Scrubbed Corpus Collector & LoRA-to-NPU Pipeline

## Context

With Phase 5A (25K EN/ES dictionaries, QWERTY autocorrect, `Backspace` undo, personal bigrams) and Phase 5B (base `Llama-3.2-1B` symmetric INT4 on Intel NPU 4, `p50=108.9 ms`, `p95=134.3 ms`, `ctx_en 7/7`, `ctx_es 6/7`, `neg 6/6 silenced`), the next step toward maximum personalization is a safe, strictly local LoRA fine-tuning and OpenVINO INT4 export pipeline.

## What We Built

- **Opt-in `CorpusCollector` (`src/predictor/corpus_collector.{h,cpp}`):**
  - Disabled by default in repo (`collect_training_data = false`).
  - Creates `~/.local/share/smartcomplete/training/` with mode `0700` and writes `corpus.jsonl` with mode `0600`.
  - Scrubs/rejects `< 20` chars, `< 4` alphabetic words, control characters, emails (`@`), URLs, file paths, secret prefixes (`sk-`, `ghp_`, `aiza`, `bearer `, etc.), long alphanumeric tokens (`>= 24` chars), and `>= 4` consecutive digits.
  - Deduplicates consecutive sentences and caps at `50,000` lines.
  - Wired into `LinuxCompleteEngine` with `current_sentence_` cleared (never recorded) on `Password`, `Url`, `Sensitive`, blocklisted apps, `Ctrl`/`Alt`/`Super`, and cursor jumps; synced with `Backspace` undo and `XCompose`.
- **LoRA training & merge (`scripts/train_lora.py`):**
  - Second-pass PII scrubber matching C++ rules.
  - Supports `--import-text` (extra local `.txt`/`.md` files) and stdlib-only `--dry-run` reporting sample count, EN/ES ratio, avg words/sentence, and readiness vs `--min-samples` (`500`).
  - Trains `q_proj`, `k_proj`, `v_proj`, `o_proj` LoRA (`r=8`, `lora_alpha=16`) on `unsloth/Llama-3.2-1B` and merges via `merge_and_unload()`.
- **One-command NPU export (`scripts/export_lora_npu.sh`):**
  - Checks readiness first, provisions ephemeral `uv` Python 3.12 venv (`torch==2.8.0+cpu`, auto-cleaned via `trap`), trains + merges, exports symmetric channel-wise INT4 (`--sym --group-size -1 --ratio 1.0`) to `llama-3.2-1b-personal-npu-ov`, and smoke-tests on Intel NPU 4 while keeping `llama-3.2-1b-base-npu-ov` intact for instant rollback.
- **Tests (`tests/corpus_collector_test.cpp`, `tests/phase5c_pipeline_test.py`):**
  - Verified `0700`/`0600` permissions, PII/secret rejection, dedup, cap, opt-in default, `Sensitive`/`Password` exclusion, `--dry-run` stats, `--import-text`, exit-code `2` under `--min-samples`, and `bash -n`.

## Verification

- `cmake --build build -j"$(nproc)"`: clean compile, **zero warnings**.
- `ctest --test-dir build --output-on-failure`: **21/21 passed (100%) in 23.39 sec**.
- Live `~/.config/linuxcomplete/linuxcomplete.conf`: `"collect_training_data": true` set (install the new C++ build via `sudo cmake --install build && systemctl --user restart omarchy-fcitx5.service` to start recording).
