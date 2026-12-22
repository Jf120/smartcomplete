# 2026-12-22 — Phase 5B-2: Base Causal Model (`Llama-3.2-1B` Symmetric INT4) on Intel NPU 4

## Context

In Phase 5B-1 (`9163095`), we added confidence gating (`--min-confidence`), EN/ES language consistency filtering (`--language-filter`), chatty meta-phrase rejection, and the 40-prompt eval script (`scripts/eval_npu_completions.py`). Running against `llmware/llama-3.2-1b-instruct-npu-ov` hit `p50=123.0 ms`, `p95=233.0 ms`, `28/40` answered, `0/40` wrong-language drift, `953 MiB` RAM — but still showed instruct-tuned quirks (`"helping me with my math problems"`, `"La conversación es muy importante para mí"`).

## What We Did

- Provisioned a temporary CPU-only export venv (`/tmp/ov-export-venv`) with `torch==2.8.0+cpu`, `optimum-intel[openvino]`, and `nncf`.
  - **Lesson learned:** `torch==2.16.0+cpu` removed `torch.jit.trace`, causing `TorchScriptPythonDecoder` to fail; pinning `torch==2.8.0+cpu` fixed the export immediately.
- Exported ungated `unsloth/Llama-3.2-1B` (32 query / 8 KV heads, matching Lunar Lake `NPU40XX` 6-tile geometry) to `~/.local/share/smartcomplete/models/llama-3.2-1b-base-npu-ov` (`744M` on disk: `112/114` layers `int4_sym` per-channel, `1/114` `int8_asym` embeddings).
- Updated `scripts/npu_autocomplete_server.py`:
  - Defaulted to `llama-3.2-1b-base-npu-ov`, `--prompt-mode raw`, `--min-confidence 0.16`, and `--max-completion-tokens 4` (keeps C++ `AiReranker`'s `max_tokens=12` from slowing NPU inference to ~310 ms).
  - Added `_trim_raw_continuation()` stopping at `\n`, `.`, `!`, `?`, `,` and capping to 1–3 words.
  - Exposed `max_completion_tokens` in `GET /health`.
- Updated `scripts/smartcomplete-npu.service`, `scripts/setup-npu-backend.sh`, `scripts/eval_npu_completions.py`, `tests/npu_server_mock_test.py`, and live `~/.config/linuxcomplete/linuxcomplete.conf`.
- Cleaned up `/tmp/ov-export-venv`, `~/.cache/huggingface/hub/models--unsloth--Llama-3.2-1B`, old `llama-3.2-1b-npu-ov` weights, and the stale 17 MiB instruct `.blob` cache.

## Live A/B Benchmark (Intel NPU 4, 40 Synthetic EN/ES Prompts)

| Metric | Instruct (`5B-1`, `max_tok=10`, `min_conf=0.15`) | Base (`5B-2`, `raw`, `max_tok=4`, `min_conf=0.16`) |
|---|---|---|
| **Latency `p50`** | `123.0 ms` | **`112.0 ms`** (-11.0 ms) |
| **Latency `p95`** | `233.0 ms` | **`132.1 ms`** (-100.9 ms) |
| **Answered** | `28 / 40 (70.0%)` | **`30 / 40 (75.0%)`** |
| **Filtered** | `11 low_confidence, 1 empty` | `9 low_confidence, 1 empty` |
| **Wrong-lang drift** | `0 / 40` | **`0 / 40`** |
| **Confidence (`min/med/max`)** | `0.021 / 0.196 / 0.410` | **`0.038 / 0.218 / 0.500`** |
| **RAM (`MemoryCurrent`)** | `953 MiB` | `954 MiB` |

Confidence gating automatically dropped low-probability web-text noise (`"à l'Univers"` `0.14`, `"audiovisualidad de"` `0.15`, `"\nThe following is"` `0.05`, `"un desprecio"` `0.09`, `"señorita"` `0.04`).
