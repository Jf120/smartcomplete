# Implementation Plan — Phase 5B (Zero-Hallucination NPU Tier 2) & Phase 5C (Local LoRA Pipeline)

> **Status:** Ready to pick up anytime.
> **Prerequisite complete:** Phase 5A (`823bc20`) — 25K EN/ES dictionaries, 501 Spanish bigrams, QWERTY `AutoCorrector` with unambiguous auto-accents, `Backspace` undo + `never_autocorrect.txt`, and stronger `user_ngram_` personal learning.
> **Live hardware baseline:** Intel Core Ultra 7 258V (Lunar Lake), **Intel NPU 4** (`/dev/accel/accel0`, `NPU40XX`, 6 tiles), `openvino-genai==2026.5.1.0` in `~/.local/share/smartcomplete/venv`, `llmware/llama-3.2-1b-instruct-npu-ov` (`p50=161.7 ms`, `p95=297.4 ms`, warm `89.4–210.5 ms`, `953 MiB` RAM, `1.08s` warm-cache load).

---

## Why These Two Phases Come Next

Phase 5A solved instant offline prediction and automatic `Space` autocorrect. The remaining weak spot is **Tier 2 NPU generative quality**:
- `Llama-3.2-1B-Instruct` is chat-tuned, so it still wants to *respond* instead of naturally completing your sentence.
- There is no **confidence gate** yet — even low-probability guesses get shown in the popup.
- There is no **language consistency check** yet — short Spanish prompts can occasionally drift into English (or vice versa).

Phase 5B fixes all three **without** training a single weight. Phase 5C (optional) adds a private, local LoRA fine-tuning pipeline once you have collected enough clean personal writing.

---

## Phase 5B — Zero-Hallucination Tier 2 NPU Completions

### Goal
Replace chatty, uncalibrated Tier 2 outputs with crisp, silent-when-unsure, language-consistent 1–3 word continuations running on Intel NPU 4 (`< 180 ms` warm, `< 1.2 GiB` RAM).

### Deliverables

#### 1. Base Causal Model for Intel NPU 4
- **Why a base model?** Base causal LMs (pretrained purely on next-token prediction) continue text directly with `apply_chat_template=False` — no prompt wrapper, no `"It seems like you're excited..."` replies, and fewer wasted tokens.
- **Candidate models:**
  - `meta-llama/Llama-3.2-1B` (base, not `-Instruct`) — same 32/8 head geometry already proven on `NPU40XX`.
  - `Qwen/Qwen2.5-1.5B` (base) — check head divisibility first before investing export time.
- **Export command (symmetric channel-wise INT4 for NPU 4):**
  ```bash
  optimum-cli export openvino \
    --model <hf-base-model-id> \
    --task text-generation-with-past \
    --weight-format int4 --sym --group-size -1 \
    ~/.local/share/smartcomplete/models/<model-name>-npu-ov
  ```
- **Lunar Lake `NPU40XX` Compatibility Checklist (from [ADR-009](../DECISIONS.md#adr-009-model-selection-llama-32-1b-npu-ov-over-qwen2-05b-int4-ov)):**
  - [ ] Attention head count divides cleanly across 6 NPU tiles (avoid `Qwen2-0.5B`'s 14 heads).
  - [ ] Weights are **symmetric** INT4 (`sym=true`, `group_size=-1`) — asymmetric `u4:f16` `DynamicDequantizeOp` is unsupported on `NPU40XX`.
  - [ ] Compiled with `MAX_PROMPT_LEN=128`, `MIN_RESPONSE_LEN=16`, and `CACHE_DIR=~/.cache/smartcomplete/openvino-npu-cache`.
  - [ ] Uses Intel's AVX2 PyPI `openvino-genai` wheel inside `~/.local/share/smartcomplete/venv` ([ADR-010](../DECISIONS.md#adr-010-isolated-uv-python-312-venv-with-intels-avx2-openvino-genai-wheel)).
- **Code changes:**
  - Add `--prompt-mode {auto,raw,instruct}` flag to `scripts/npu_autocomplete_server.py` so base models run with `apply_chat_template=False` and no `PLAIN_CONT` wrapper, while keeping `instruct` mode available as a fallback.

#### 2. Token-Probability Confidence Gating
- **Why?** A great keyboard stays **quiet** when unsure rather than showing low-confidence junk.
- **Implementation in `scripts/npu_autocomplete_server.py`:**
  - Enable scores/logprobs in `openvino_genai.GenerationConfig` (inspect exact `openvino-genai==2026.5.1.0` fields on `DecodedResults`, e.g., `scores`).
  - Compute the probability of the first 1–2 generated tokens (`exp(logprob)` / softmax peak).
  - Add `--min-confidence` CLI/env option (default `0.35`, tunable in `smartcomplete-npu.service`).
  - If top-token confidence `< min_confidence`, return `""` (empty choice) so the C++ engine leaves Tier 1 candidates untouched.
  - Include optional `"confidence"` metadata field in the JSON response (backwards-compatible with OpenAI clients).

#### 3. Bilingual Language Consistency Filter
- **Why?** Short 2-word prompts (`"Nos vemos "`, `"En el "`) can still drift into the wrong language.
- **Implementation in `scripts/npu_autocomplete_server.py` (stdlib, zero extra deps):**
  - Lightweight stopword + diacritic heuristic on the trailing 6–8 words of context (`en`, `es`, or `ambiguous`).
  - If context is clearly `es` and completion contains strong English-only function words (`the`, `and`, `with`, `your`, `would`, `could`, `because`, `about`, `that`, `this`) without Spanish markers, discard it (`""`) unless confidence `>= 0.75` (allows intentional Spanglish when the model is very sure).
  - Mirror check for clearly `en` context producing Spanish-only markers (`¿`, `¡`, `ñ`, `del`, `las`, `los`, `una`, `para`, `pero`, `está`, `también`).
  - Add `--language-filter {on,off}` flag (default `on`).

#### 4. In-Context Personal Phrase Memory (Mini-RAG, No Training)
- **Why?** Injecting 2–3 relevant phrases you actually type gives instant personalization with zero retraining cost.
- **Design:**
  - Read top entries (strictly opt-in, read-only) from `~/.local/share/linuxcomplete/user/learned_bigrams.txt`.
  - Only when the current context shares a trailing word with a learned user phrase, surface or boost that continuation directly (or include a tiny 1-line hint within the `MAX_PROMPT_LEN=128` budget for instruct models).
  - Never read or inject anything from `Password`, `Url`, or `Sensitive` fields (already enforced by the engine).

#### 5. Verification & Benchmark Suite
- Add `scripts/eval_npu_completions.py` with **~40 synthetic EN + ES prompts** (no PII):
  - Clear continuations (should produce crisp 1–3 words in matching language).
  - Ambiguous/open-ended prompts (should often stay silent when confidence gating is on).
  - Spanglish / short-context edge cases.
- **Target acceptance criteria:**
  - Warm latency: **`p50 < 180 ms`** on Intel NPU 4.
  - Memory: **`MemoryPeak < 1.2 GiB`** (`MemoryMax=2000M`).
  - Wrong-language drift rate: **`< 5%`** on clear EN/ES prompts.
  - Chat endpoint `/v1/chat/completions`: still functional if keeping instruct model as secondary or documented trade-off for base model.
- Add unit tests for confidence gating and language filtering in `tests/npu_server_mock_test.py`.
- Record real before/after benchmarks in `docs/diary/` and update `docs/DECISIONS.md` (`ADR-013`).

### Files Expected to Touch in Phase 5B
- `scripts/npu_autocomplete_server.py`
- `scripts/smartcomplete-npu.service`
- `scripts/setup-npu-backend.sh`
- `scripts/eval_npu_completions.py` *(new)*
- `tests/npu_server_mock_test.py`
- `docs/DECISIONS.md`, `docs/HOW_IT_WORKS.md`, `docs/USER_GUIDE.md`, `docs/HANDOFF.md`, `docs/diary/`

---

## Phase 5C (Optional) — Local LoRA Fine-Tuning → OpenVINO INT4 Pipeline

### When to Start Phase 5C
Only start Phase 5C **after** Phase 5B is live **and** all three hold:
1. You have used SmartComplete daily for a couple of weeks and still see domain-specific style gaps that base model + Tier 1 personal bigrams don't cover.
2. You have **2,000–5,000 clean, non-sensitive local sentences** (English, Spanish, or Spanglish) ready for training.
3. You are comfortable periodically re-running a 15–30 minute export/swap script.

### Pipeline Overview
1. **Opt-in local dataset collector (strictly local & gitignored):**
   - Disabled by default (`"collect_training_data": false`).
   - Only logs completed, non-sensitive sentences (`!bypass && !sensitive`) to `~/.local/share/smartcomplete/training/corpus.jsonl` with automatic scrubbing of emails, URLs, numbers/codes, and short (< 4 word) fragments.
   - **Never commit** `corpus.jsonl`, LoRA adapters, or merged personal checkpoints to Git.
2. **LoRA fine-tuning & merge (`scripts/train_lora.py`):**
   - Use `peft` + `trl` (or `transformers` causal LM trainer) targeting attention projections (`q_proj`, `k_proj`, `v_proj`, `o_proj`), rank `r=8..16`, `lora_alpha=16..32`, 1–3 epochs, low learning rate (`1e-4` to `2e-4`).
   - Merge adapter cleanly into the base Hugging Face model (`merge_and_unload()`).
   - Run on a CUDA GPU machine if available (or overnight CPU/Arc GPU if small dataset).
3. **OpenVINO NPU 4 export & safe swap:**
   ```bash
   optimum-cli export openvino \
     --model ./merged-personal-base \
     --task text-generation-with-past \
     --weight-format int4 --sym --group-size -1 \
     ~/.local/share/smartcomplete/models/personal-npu-ov
   rm -rf ~/.cache/smartcomplete/openvino-npu-cache/*
   ```
   - Point `smartcomplete-npu.service` at the new directory and restart.
4. **A/B evaluation:**
   - Run `scripts/eval_npu_completions.py` against both the base NPU model and `personal-npu-ov`, comparing perplexity/next-word accuracy, latency, and RAM.
   - Keep the previous model directory as instant rollback until the personalized model wins clearly.
5. **Privacy checklist:**
   - Verify `~/.local/share/smartcomplete/training/` has mode `0700`.
   - Ensure zero personal sentences appear in logs, diary entries, tests, or Remembro.

---

## Quick Resume Command (When Picking Up Phase 5B)
```bash
cd ~/Documents/projects/smartcomplete
git status
git log -n 5 --oneline
curl --noproxy 127.0.0.1 -sf http://127.0.0.1:11439/health && echo ""
```
Then tell your agent: *"Pick up Phase 5B from `docs/plans/02-phase5b-5c-npu-base-model-and-lora.md`."*
