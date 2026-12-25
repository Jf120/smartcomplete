# Agent Handoff — SmartComplete Fork (`Jf120/smartcomplete`)

## Project Goal

Evolve this fork of `ekremx25/smartcomplete` into a **Hex Keyboard–style**, system-wide predictive autocomplete engine for Arch Linux / Omarchy (Wayland + Hyprland + Fcitx5):
- **Tier 1 (instant, < 5 ms):** Bilingual EN/ES C++ trie (accent-insensitive matching on a US keyboard), typo map, bigrams, phrases, grammar rules, and fast personal learning.
- **Tier 2 (async, non-blocking, debounced ~90–100 ms):** Rolling ~150-char UTF-8 context buffer calling a battery-friendly local Intel NPU OpenVINO GenAI server (`unsloth/Llama-3.2-1B` base, symmetric INT4) on `127.0.0.1:11439` for 1–3 word continuations (with confidence gating and EN/ES language consistency filtering).

Documentation:
- [`docs/USER_GUIDE.md`](USER_GUIDE.md) — Product manual (setup, shortcuts, config reference, reusing the NPU server, troubleshooting)
- [`docs/HOW_IT_WORKS.md`](HOW_IT_WORKS.md) — Educational deep-dive & glossary explaining every technology in the stack
- [`docs/DECISIONS.md`](DECISIONS.md) — Architecture Decision Records (ADR-001 through ADR-011)

Full architecture and roadmap:
- [`docs/plans/01-hex-style-local-llm-autocomplete.md`](plans/01-hex-style-local-llm-autocomplete.md)
- [`docs/plans/02-phase5b-5c-npu-base-model-and-lora.md`](plans/02-phase5b-5c-npu-base-model-and-lora.md) *(next phases: base NPU model, confidence gating, language filter, optional LoRA)*
Engineering diary:
- [`docs/diary/2026-12-20-fork-and-baseline.md`](diary/2026-12-20-fork-and-baseline.md)
- [`docs/diary/2026-12-21-phase2-rolling-context-and-async-client.md`](diary/2026-12-21-phase2-rolling-context-and-async-client.md)
- [`docs/diary/2026-12-21-phase3-4-npu-generative-and-bilingual.md`](diary/2026-12-21-phase3-4-npu-generative-and-bilingual.md)
- [`docs/diary/2026-12-21-phase5a-autocorrect-and-bilingual-data.md`](diary/2026-12-21-phase5a-autocorrect-and-bilingual-data.md)
- [`docs/diary/2026-12-22-phase5b-base-npu-model-and-gating.md`](diary/2026-12-22-phase5b-base-npu-model-and-gating.md)
- [`docs/diary/2026-12-24-phase5c-corpus-collector-and-lora-pipeline.md`](diary/2026-12-24-phase5c-corpus-collector-and-lora-pipeline.md)

## Repo State

- **Local path:** `~/Documents/projects/smartcomplete`
- **Remotes:**
  - `origin` → `https://github.com/Jf120/smartcomplete.git`
  - `upstream` → `https://github.com/ekremx25/smartcomplete.git`
- **`main`:** Includes `feat/ux-tweaks` (`310e980`, fast-forward merged locally; not pushed yet).
- **`feat/phase2-async-context`:** Ends at `9ec8889` (Phase 2 + XCompose forwarding; not pushed yet).
- **Current branch:** `feat/phase5a-autocorrect-and-learning` (built on `feat/phase3-4-npu-bilingual` @ `34f3e06`; not pushed yet).
- **Verified status:** `ctest --test-dir build --output-on-failure` → **21/21 passed (100%) in 23.39 sec**, zero compiler warnings.
- **Live Intel NPU 4 status:** `smartcomplete-npu.service` active on `127.0.0.1:11439` (`device: "NPU"`, `backend: "openvino_genai_py"`, `model: "llama-3.2-1b-base-npu-ov"`, `prompt_mode: "raw"`, `min_confidence: 0.15`, `repetition_penalty: 1.05`, `max_completion_tokens: 4`, 60-prompt eval: `p50=108.9 ms`, `p95=134.3 ms`, `42/54 (77.8%)` pos answered, `ctx_en 7/7`, `ctx_es 6/7`, `neg 6/6 silenced`, `0/54` wrong-lang drift, `MemoryCurrent=954 MiB`).

## What Is Done

### Live System Configuration
- `~/.config/omarchy/keyboard-layouts`: `XKBLAYOUT=us` / `XKBVARIANT=` (`latam` permanently removed).
- `~/.config/fcitx5/config`: `ActiveByDefault=True`, empty `[Hotkey/AltTriggerKeys]` (no accidental `Shift_L` toggle).
- `~/.XCompose`: `<Multi_key> <space> <n> : "Your Full Name"`.
- `~/.config/linuxcomplete/linuxcomplete.conf`: `disabled_programs_extend` includes `ghostty`, `nvim`, `vim` (Antigravity enabled); `auto_correct_enabled: true`.

### Bug Fixes + Phase 3 + Phase 4 (`feat/phase3-4-npu-bilingual`)
1. **3 live bugs fixed:**
   - `CapabilityFlag::Sensitive` now keeps Tier 1 offline predictions visible (only `Url | Password` fully bypass), while never learning words, retaining context, or calling Tier 2 AI.
   - `Super` shortcuts now flush & pass through alongside `Ctrl`/`Alt`.
   - Blocklist prefix matching now requires pattern length `>= 4` (so `"st"` doesn't block `"steam"`/`"studio"`).
   - Added `LINUXCOMPLETE_DEBUG=1` once-per-IC bypass logging.
2. **Phase 3 — Generative Tier 2 + Intel NPU OpenVINO server (LIVE on Lunar Lake NPU 4):**
   - `AiReranker` / `AsyncAiReranker` support `ai_mode: "generate"` and `ai_max_words: 3` via `/v1/completions` (progressive 1–3 word continuations, cached & deduplicated ahead of Tier 1, even with 0 Tier 1 hits).
   - Added `scripts/npu_autocomplete_server.py` (OpenAI-compatible `/health`, `/v1/models`, `/v1/completions`, `/v1/chat/completions` on `127.0.0.1:11439`, prefers Intel's AVX2 Python `openvino_genai` wheel with `libopenvino_genai_c.so` fallback, concise continuation prompt wrapper + echo cleanup, `--idle-unload-seconds`, 0% idle polling, `--mock` mode), `scripts/smartcomplete-npu.service`, and `scripts/setup-npu-backend.sh`.
   - Model: `llmware/llama-3.2-1b-instruct-npu-ov` (symmetric channel-wise INT4; `Qwen2-0.5B-Instruct-int4-ov` was incompatible with NPU 4's 6 tiles & asymmetric `u4` dequantization).
   - Arch workaround: `extra/openvino-intel-npu-plugin` is compiled without `-mavx2` (`util_xarch.cpp:1538`), so `setup-npu-backend.sh` provisions an isolated `uv` Python 3.12 venv (`~/.local/share/smartcomplete/venv`) with Intel's official `openvino-genai` PyPI wheel (`2026.5.1.0`).
   - Live metrics: `p50 = 161.7 ms`, `p95 = 297.4 ms` (warm `89.4–210.5 ms`), `953 MiB` RAM, `/v1/chat/completions` verified.
   - Why not `omarchy-local-ai`? Its catalog only ships large Vulkan GPU recipes (e.g. `inkling-2-mini-llamacpp`, ~20 GiB load on Arc 140V) with no tiny NPU autocomplete model. Exposing standard OpenAI HTTP on `127.0.0.1:11439` keeps battery use minimal while letting other local scripts/agents reuse it.
3. **Phase 4 — Bilingual EN/ES Tier 1:**
   - Accent-insensitive UTF-8 folding (`á/é/í/ó/ú/ü/ñ`) in `text_utils.cpp` and `Trie::search()`, plus `std::max` frequency retention in `Trie::insert()`.
   - Curated Spanish assets: `data/dict/es_ES.txt` (576 words), `data/frequency/es_freq.txt`, `data/ngram/es_bigrams.txt` (200 entries), `data/ngram/es_phrases.txt` (59 entries).
   - Config `"languages": ["en", "es"]` loads Spanish automatically alongside English without switching keyboard layouts.
4. **Tests:**
   - Updated `tests/blocklist_test.cpp` and `tests/engine_phase2_regression.cpp`.
   - Added `tests/phase3_phase4_regression.cpp` and `tests/npu_server_mock_test.py`.

## Build, Test, and Install Loop (Omarchy-Safe)

```bash
cd ~/Documents/projects/smartcomplete
cmake -B build -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
sudo cmake --install build
systemctl --user restart omarchy-fcitx5.service
```

To enable/reinstall the battery-friendly Intel NPU local model (`llmware/llama-3.2-1b-instruct-npu-ov` via `uv` Python 3.12 + Intel's AVX2 `openvino-genai` wheel):
```bash
~/Documents/projects/smartcomplete/scripts/setup-npu-backend.sh
```

### Gotchas / Do Not Forget
- **Do NOT run `./install.sh`:** it mutates Hyprland autostart/env config that Omarchy already manages for Fcitx5.
- **Test popup outside blocklisted apps:** `antigravity`, `ghostty`, `nvim`, and `vim` are intentionally blocklisted in `~/.config/linuxcomplete/linuxcomplete.conf` — test predictions in Firefox, Omamail, or a plain text field.
- **Stop `omarchy-fcitx5.service` before editing `~/.config/fcitx5/profile` or `~/.config/fcitx5/config`**, or use `/usr/share/omarchy/bin/omarchy-restart-xcompose`.
- **Debug bypasses live:** launch Fcitx5 with `LINUXCOMPLETE_DEBUG=1` to see which `ic->program()` or capability flag triggered bypass.

### Phase 5A (`feat/phase5a-autocorrect-and-learning`)
1. **Corpus-calibrated bilingual data (`scripts/build_bilingual_data.py`):**
   - `data/frequency/en_freq.txt`: 25,328 calibrated entries (upgraded 218 artificially low legacy scores like `hello 250→2932`, `tomorrow 160→2752`, `open 24→2723`, `always 42→3011`).
   - `data/dict/es_ES.txt`: 25,001 Spanish words (up from 576; blocked 2,670 unaccented typo folds + stray `manana`).
   - `data/frequency/es_freq.txt`: 25,002 calibrated entries; `data/ngram/es_bigrams.txt`: 501 conversational bigrams.
2. **QWERTY-aware `AutoCorrector` (`src/predictor/autocorrect.{h,cpp}`):**
   - Unambiguous Spanish accent restoration (3,928 entries) + QWERTY-weighted Damerau-Levenshtein across top 45,000 indexed words (`freq >= 60`).
   - Strict safety gate (skips acronyms, `camelCase`, digits/symbols, valid words, ambiguous ES words, and `never_autocorrect.txt`).
   - Immediate `Backspace` undo via `SurroundingText` reverting the correction and persisting `never_autocorrect.txt`.
3. **Personal learning & bug fixes:**
   - Fixed upstream `filter_candidates()` prefix-drop bug and `update_candidates()` same-length filter using `Candidate::is_correction`.
   - Fixed `text_utils::match_case_to_buffer()` leading uppercase preservation (`Teh`→`The`, `Manana`→`Mañana`).
   - Raised `user_ngram_` weight (`6→500`, `previous_word_` `4→120`), added autosave every 25 words, and added Spanish sentence starters.
   - Added `tests/autocorrect_test.cpp` (`19/19` CTest passing).

### Phase 5C (Opt-In Collector & LoRA Pipeline)
- Implemented `CorpusCollector` (`src/predictor/corpus_collector.{h,cpp}`) wired into `LinuxCompleteEngine` (default `false` in repo; enabled in live user config). Writes `0600` JSONL inside a `0700` dir after PII/secret scrubbing; never records `Password`, `Url`, `Sensitive`, or blocklisted apps.
- Added `scripts/train_lora.py` (`--dry-run`, `--import-text`, LoRA `q/k/v/o_proj` `r=8` train & merge) and `scripts/export_lora_npu.sh` (ephemeral `uv` venv, symmetric INT4 export to `llama-3.2-1b-personal-npu-ov`, keeps base intact for rollback).
- Added `tests/corpus_collector_test.cpp` and `tests/phase5c_pipeline_test.py` (**21/21** CTest passing).

## Next Steps (Continue Here)

1. Install latest C++ build (includes `Escape`/undo fix + Phase 5C collector):
   `cd ~/Documents/projects/smartcomplete && sudo cmake --install build && systemctl --user restart omarchy-fcitx5.service`
2. Check corpus readiness anytime: `/usr/bin/python3 scripts/train_lora.py --dry-run`.
3. Once `>= 500` clean sentences exist (or bootstrapped via `--import-text`), run `./scripts/export_lora_npu.sh`, A/B benchmark with `scripts/eval_npu_completions.py`, and promote if it beats base.
