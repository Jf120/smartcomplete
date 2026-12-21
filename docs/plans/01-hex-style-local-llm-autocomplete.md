# 01 — Hex-Style Local Transformer Autocomplete on Omarchy / Fcitx5

## Objective

Build a fast, Hex Keyboard–inspired, system-wide predictive autocomplete engine on Arch Linux / Omarchy (Wayland + Hyprland + Fcitx5) by evolving this fork of `ekremx25/smartcomplete`:

- **Instant mid-word completion (< 5 ms):** Keep typing snappy with zero stutter using trie prefix search, typo correction, bigrams, and persisted user frequency learning.
- **Smart context-aware prediction (< 50–80 ms async):** Add a rolling sentence buffer and a persistent, non-blocking local small-transformer backend (`SmolLM2-135M` or `Qwen2.5-0.5B` quantized via `llama-server` with KV-cache reuse, or OpenVINO on Intel NPU) that both reranks candidates and suggests 1–3 word continuations.
- **Bilingual support (EN/ES):** Support smooth English and Spanish completion without manual layout toggling.
- **Zero interference in dev tools:** Automatic pass-through in terminals, shells, multiplexers, and code editors.

## Architecture Decision Record (ADR)

### Context

Wayland intentionally isolates applications from arbitrary global keyloggers, so system-wide text prediction belongs in an Input Method Framework. Omarchy already ships and runs **Fcitx5** (`fcitx5`, `fcitx5-gtk`, `fcitx5-qt`) via `omarchy-fcitx5.service`.

Stock `ekremx25/smartcomplete` (MIT, C++17 + CMake, 11+ CTest suites) already solves the hardest platform plumbing:
- Fcitx5 Wayland engine lifecycle, candidate popups, and `Tab`/`Enter`/`Space`/`Esc` commit semantics.
- Data-driven trie (84K words), bigrams (48K), phrases (787), grammar rules (26K+), typo map, and emoji shortcodes (303).
- User-frequency learning (10× boost persisted to disk).
- Terminal pass-through blocklist (27 terminals/shells + `disabled_programs_extend`).

However, its current `AiReranker` falls short of a Hex-like experience:
1. **Rerank-only:** Reorders existing local candidates; cannot generate novel next-word or multi-word continuations.
2. **2-word context:** Passes only `previous_word` and `last_word`, losing sentence meaning and tone.
3. **Synchronous subprocess:** Uses blocking `fork()/execvp(curl)` per request, risking typing stalls if latency spikes.
4. **English-only data:** `data/` currently contains only `en_US` assets.

### Options Considered

1. **Build an Fcitx5 addon + LLM daemon from scratch:** Maximum control, but reinvents key handling, candidate UI, pass-through, and regression tests.
2. **Switch to IBus (`ibus-llm-assist`):** Wrong IME for Omarchy (would replace `omarchy-fcitx5.service` and break native integration).
3. **Fork `ekremx25/smartcomplete` into a 2-tier hybrid engine (Chosen):** Keep the battle-tested Fcitx5 engine and offline Tier 1 strategies, then evolve the context buffer and AI layer into an async Tier 2 local transformer backend.

### Chosen Path & Trade-offs

- **Tier 1 (synchronous, < 5 ms):** Existing C++ trie, typo map, bigrams, phrases, grammar rules, and user learning. Always available offline.
- **Tier 2 (asynchronous, debounced ~80–120 ms, never blocks keystrokes):** Rolling ~150-char context buffer sent over a persistent local connection (Unix socket or `127.0.0.1` keep-alive HTTP to `llama-server` / OpenVINO) to a tiny quantized causal LM. Results merge into Fcitx5's candidate list using a generation counter to discard stale responses.
- **Simplicity first:** Validate stock Fcitx5 UX and latency on Omarchy before adding a background neural daemon. If the daemon is stopped or times out, Tier 1 handles every keystroke transparently.

## Phased Roadmap & Scope

### Phase 1 — Omarchy Baseline & Pass-through
- **Goal:** Run stock `smartcomplete` cleanly from this fork on Omarchy without modifying Omarchy-managed Hyprland configs.
- **Actions:**
  - Install build dependency `nlohmann-json`, build with `cmake -B build -DCMAKE_INSTALL_PREFIX=/usr`, run `ctest`, install via `sudo cmake --install build`.
  - Skip upstream `./install.sh` (mutates Hyprland autostart/env files) and skip `PKGBUILD` (points to the legacy `linuxcomplete.git` URL).
  - Configure `~/.config/linuxcomplete/linuxcomplete.conf` with `disabled_programs_extend` for `ghostty`, `antigravity`, `antigravity-ide`, `nvim`, and `vim`.
  - Add `linuxcomplete` to `~/.config/fcitx5/profile` and restart `omarchy-fcitx5.service`.
- **Verification:** Confirm smooth typing and pass-through across browsers, chat/notes apps, Ghostty, and Neovim/IDEs.

### Phase 2 — Rolling Context & Async Non-Blocking Client
- **Goal:** Never block keystrokes and give the predictor real sentence context.
- **Files:**
  - `src/engine/engine.h`, `src/engine/engine.cpp`
  - `src/predictor/ai_reranker.h`, `src/predictor/ai_reranker.cpp`
  - `tests/ai_reranker_regression.cpp` (plus new async/context unit test)
- **Actions:**
  - Maintain a rolling ~150-character context buffer in the engine (reset on focus change, password fields, cursor jumps, and hard sentence boundaries where appropriate).
  - Replace blocking `fork()/execvp(curl)` with a persistent local client on a dedicated worker thread using a debounce timer (~80–120 ms) and monotonically increasing generation IDs.
  - Trigger Fcitx5 UI candidate refresh on the main loop only if the generation ID still matches the current buffer state.
- **Verification:** Keystroke latency stays < 5 ms even when the backend sleeps or is killed mid-request; stale replies are dropped cleanly.

### Phase 3 — Generative Small-Transformer Completions
- **Goal:** Predict 1–3 word continuations like Hex Keyboard instead of only reordering dictionary hits.
- **Files:**
  - `src/predictor/ai_reranker.h`, `src/predictor/ai_reranker.cpp`
  - `src/predictor/predictor.h`, `src/predictor/predictor.cpp`
  - `config/linuxcomplete.conf`
- **Actions:**
  - Connect Tier 2 to a local `llama-server` (or OpenVINO/NPU backend) running a small quantized model (`SmolLM2-135M` or `Qwen2.5-0.5B` Q4) with KV-cache prefix reuse.
  - Benchmark p50/p95 latency and RAM/idle power draw on Intel Core Ultra 7 258V (CPU vs Arc 140V vs Intel NPU).
  - Merge Tier 2 next-word/phrase candidates with Tier 1 candidates using confidence weighting and deduplication.
- **Verification:** p95 completion latency ≤ 80 ms on word boundaries; measurable improvement in next-word hit rate over pure bigram baseline on synthetic EN/ES test prompts.

### Phase 4 — Bilingual (EN/ES) & Personal Adaptation
- **Goal:** Seamless English and Spanish completion without switching Fcitx5 input methods.
- **Files:**
  - `data/dict/`, `data/frequency/`, `data/ngram/`, `data/rules/`
  - `src/predictor/dictionary.*`, `src/predictor/ngram.*`, `src/predictor/predictor.*`
- **Actions:**
  - Evaluate whether the small bilingual LM (`Qwen2.5-0.5B` / similar) covers ES next-word quality well enough on its own, and add compact Spanish frequency/dictionary lists to Tier 1 for instant mid-word completion.
  - Keep user-learned vocabulary persisted and boosted separately from base dictionaries.
- **Verification:** Synthetic mixed EN/ES typing benchmark shows accurate mid-word and next-word predictions in both languages without manual toggling.

## Verification Criteria

- **Tests:** `ctest --test-dir build --output-on-failure` passes all existing suites (`linuxcomplete_english_grammar_sanity`, `linuxcomplete_predictor_learning_regression`, `linuxcomplete_predictor_quality_regression`, `linuxcomplete_ai_reranker_regression`, `linuxcomplete_english_data_regression`, `linuxcomplete_data_quality_regression`, `linuxcomplete_text_utils`, `linuxcomplete_grammar_index`, `linuxcomplete_emoji_index`, `linuxcomplete_blocklist`, `linuxcomplete_rules_validation`, `linuxcomplete_rules_tool_regression`, `linuxcomplete_engine_shortcuts_regression`) plus new Phase 2–4 tests.
- **Build:** Clean Release/Debug CMake builds with zero new warnings.
- **Benchmarks:** Record p50/p95 latency, idle RAM, and idle CPU draw using synthetic prompts in `docs/diary/`.
- **Live check:** Verify Wayland candidate popup positioning, commit keys, password-field skipping, and terminal/editor pass-through.

## Privacy Note

In this public fork, keep all documentation, benchmarks, and test fixtures strictly free of personal data, API keys, or private text samples — use only synthetic examples and aggregate metrics.
