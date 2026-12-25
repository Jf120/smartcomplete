# Architecture Decision Records (ADRs)

This document records every major technical and product decision made in this fork of `ekremx25/smartcomplete`, including the context, alternatives considered, rationale, trade-offs, and measured outcome.

> **Why keep ADRs?** Code shows *what* the system does today; ADRs explain *why* it is built this way and prevent future contributors from accidentally re-introducing bugs or discarded approaches.

---

## Index

| ID | Title | Status | Area |
|---|---|---|---|
| [ADR-001](#adr-001-forking-smartcomplete--omarchy-safe-install) | Forking `smartcomplete` & Omarchy-Safe Install | Accepted | Build / OS |
| [ADR-002](#adr-002-ux-baseline-tweaks-tab-only-accept-typo-cleanup-faster-learning) | UX Baseline Tweaks (`Tab`-Only, Typo Cleanup, Learning) | Accepted | UX |
| [ADR-003](#adr-003-two-tier-prediction-architecture) | Two-Tier Prediction Architecture | Accepted | Architecture |
| [ADR-004](#adr-004-persistent-libcurl-client--generation-counter-cancellation) | Persistent `libcurl` Client & Generation Counter | Accepted | Async / Net |
| [ADR-005](#adr-005-native-fcitx5-xcompose--us-only-xkb-layout) | Native Fcitx5 XCompose & US-Only XKB Layout | Accepted | Input Stack |
| [ADR-006](#adr-006-privacy--reliability-guards) | Privacy & Reliability Guards | Accepted | Privacy / UX |
| [ADR-007](#adr-007-bilingual-en--es-tier-1-without-layout-switching) | Bilingual EN/ES Tier 1 Without Layout Switching | Accepted | NLP / Data |
| [ADR-008](#adr-008-dedicated-intel-npu-loopback-server-over-omarchy-local-ai) | Dedicated Intel NPU Loopback Server vs `omarchy-local-ai` | Accepted | Local AI |
| [ADR-009](#adr-009-model-selection-llama-32-1b-npu-ov-over-qwen2-05b-int4-ov) | Model Selection: `llama-3.2-1b-npu-ov` vs `qwen2-0.5b` | Accepted | Local AI |
| [ADR-010](#adr-010-isolated-uv-python-312-venv-with-intels-avx2-openvino-genai-wheel) | Isolated `uv` Venv + Intel AVX2 `openvino-genai` Wheel | Accepted | Packaging |
| [ADR-011](#adr-011-continuation-prompt-wrapper--chat-template-eos-stopping) | Continuation Prompt Wrapper & Chat-Template EOS | Accepted | Prompting |
| [ADR-012](#adr-012-corpus-calibrated-bilingual-data-qwerty-autocorrect-backspace-undo--personal-bigram-weighting) | Corpus Bilingual Data, QWERTY Autocorrect & Undo | Accepted | NLP / UX |
| [ADR-013](#adr-013-phase-5b--base-causal-model-llama-32-1b-symmetric-int4--confidence-gating--language-filter) | Base Causal Model + Confidence Gating + Lang Filter | Accepted | Local AI |
| [ADR-014](#adr-014-phase-5c--opt-in-pii-scrubbed-local-corpus-collector--lora-to-openvino-int4-pipeline) | Opt-In Corpus Collector & LoRA NPU Pipeline | Accepted | Local AI / Privacy |

---

## ADR-001: Forking `smartcomplete` & Omarchy-Safe Install

- **Context:** We wanted system-wide, Hex Keyboard–style predictive autocomplete on Arch Linux / Omarchy (Wayland + Hyprland + Fcitx5). Writing a Fcitx5 addon, dictionary loader, grammar engine, and CMake/CTest harness from scratch would duplicate months of working code.
- **Options Considered:**
  1. Build a brand-new Wayland/Fcitx5 daemon from scratch.
  2. Fork `ekremx25/smartcomplete` and run its bundled `./install.sh`.
  3. Fork `ekremx25/smartcomplete` and install only the compiled Fcitx5 plugin via `cmake --install build`.
- **Decision:** Option 3 — fork `ekremx25/smartcomplete` (preserving `upstream` remote) and always install via `cmake -B build -DCMAKE_INSTALL_PREFIX=/usr && cmake --build build && sudo cmake --install build`, restarting `omarchy-fcitx5.service`.
- **Why / Trade-offs:** `./install.sh` edits Hyprland autostart/environment files and Fcitx5 profile settings that Omarchy already manages, risking broken updates or conflicting keybinds. Installing only the addon keeps OS configuration clean and predictable. Trade-off: users on Omarchy configure `~/.config/fcitx5/` and `~/.config/linuxcomplete/` manually (documented in [`USER_GUIDE.md`](USER_GUIDE.md)).
- **Outcome:** Clean, repeatable build/test/install loop on `main` (`310e980`) with zero edits to Omarchy system configs.

---

## ADR-002: UX Baseline Tweaks (`Tab`-Only Accept, Typo Cleanup, Faster Learning)

- **Context:** Real-world typing in upstream `smartcomplete` felt intrusive: pressing `Enter` accepted a suggestion instead of submitting a message/newline, several aggressive typo rules rewrote valid words or acronyms, and personal learning required too many repetitions to overtake default dictionary frequencies.
- **Options Considered:**
  1. Keep `Enter` accepting highlighted candidates.
  2. Make `Tab` the sole accept key (`Enter` always inserts a newline / submits).
  3. Remove only broken typo rules vs disabling the typo map entirely.
- **Decision:**
  - `Tab` accepts suggestions; `Enter` flushes the buffer and passes through to the app.
  - Punctuation keys (`.`, `!`, `?`, `,`, `;`, `:`, `'`) flush literal input + punctuation rather than accepting candidates, keeping `Tab` (and explicit click) as the only accept path.
  - Removed 11 false-positive typo rules while keeping genuine common typos (`dont` → `don't`, etc.).
  - Tuned personal learning weights so repeated user selections rise quickly in ranking.
- **Why / Trade-offs:** Muscle memory across chat apps, forms, and editors expects `Enter` to send or add a newline — accidentally inserting a wrong word is far more frustrating than pressing `Tab`. Keeping curated typo fixes retains value without fighting intentional text.
- **Outcome:** Committed on `main` (`310e980`); regression tests verify `Enter` never hijacks submissions.

---

## ADR-003: Two-Tier Prediction Architecture

- **Context:** A local LLM takes ~90–210 ms per prediction on an Intel NPU (or hundreds of ms on CPU). Blocking keystrokes on an LLM makes typing feel sluggish and breaks flow; relying only on a static dictionary misses multi-word, context-aware continuations like Hex Keyboard.
- **Options Considered:**
  1. Tier 1 only (dictionary/n-grams/rules — fast, no sentence awareness).
  2. LLM only (context-aware, but slow on every keypress and drains battery).
  3. Two-tier hybrid: instant Tier 1 (`< 5 ms`) + rolling context + debounced async Tier 2 (`~90–100 ms`).
- **Decision:** Option 3 — **Tier 1** (`Predictor`, pure C++17) answers synchronously on every keypress in `< 5 ms`. A **rolling UTF-8 context buffer** (~150 chars, `RollingContextBuffer`) tracks recent text, and **Tier 2** (`AsyncAiReranker`) fires only after a debounce pause (~90 ms) on a background thread.
- **Why / Trade-offs:** Typing never stalls, even if the AI server is offline, busy, or unloaded to save battery. When the user pauses briefly, Tier 2 enriches or prepends 1–3 word continuations seamlessly via Fcitx5's `EventDispatcher`. Trade-off: slightly higher architectural complexity (thread coordination and stale-response cancellation, addressed in ADR-004).
- **Outcome:** Instant keystroke feedback with seamless async AI upgrades.

---

## ADR-004: Persistent `libcurl` Client & Generation Counter Cancellation

- **Context:** Upstream `AiReranker` spawned a new process on every AI request using `fork()/execvp("curl", ...)` synchronously inside the prediction call. On every word, that paid process-spawn overhead, TCP handshake overhead, and blocked the input method.
- **Options Considered:**
  1. Keep `fork()/execvp("curl")` on a background thread.
  2. Write raw POSIX sockets for HTTP/1.1.
  3. Use `libcurl` directly with a persistent handle (HTTP/1.1 keep-alive + optional Unix socket), `CURLOPT_NOPROXY` for loopback, `CURLOPT_XFERINFOFUNCTION` cancellation, and a monotonic generation counter.
- **Decision:** Option 3 — implemented in `src/predictor/ai_reranker.{h,cpp}`, paired with `Instance::eventDispatcher().scheduleWithContext(...)` in `src/engine/engine.cpp` to marshal UI updates safely back onto Fcitx5's main event loop.
- **Why / Trade-offs:**
  - Persistent `libcurl` eliminates fork/exec and TCP handshake latency (saving ~10–40 ms per call).
  - Supporting `CURLOPT_UNIX_SOCKET_PATH` enables zero-TCP local IPC if desired.
  - Explicitly setting `CURLOPT_NOPROXY` (`127.0.0.1,localhost,::1,[::1]` for TCP, `*` for Unix sockets) prevents system/sandbox `http_proxy` variables from hijacking loopback requests with `400 Bad Request`.
  - A monotonic `generation` counter (bumped on every keystroke and arrow key) plus `CURLOPT_XFERINFOFUNCTION` aborts obsolete in-flight requests and guarantees stale predictions never overwrite fresh candidates.
  - UI updates in Fcitx5 are not thread-safe, so marshaling via `scheduleWithContext` prevents races and use-after-free when an `InputContext` closes.
- **Outcome:** Committed on `feat/phase2-async-context` (`3b09d56`), verified by `context_buffer_test`, `async_ai_reranker_test`, and `engine_phase2_regression`.

---

## ADR-005: Native Fcitx5 XCompose & US-Only XKB Layout

- **Context:** Two painful live bugs hit daily bilingual typing:
  1. Omarchy's keyboard indicator cycled `us → latam → linuxcomplete` without resetting the XKB layout back to `us`, causing Spanish (`latam`) punctuation/symbols to leak unexpectedly.
  2. `Shift+CapsLock` (`Multi_key` / XCompose) for typing accents (`á é í ó ú ñ`) and custom text macros stopped working under `linuxcomplete`, and `[Hotkey/AltTriggerKeys] 0=Shift_L` silently toggled SmartComplete off whenever `Shift_L` was tapped alone.
- **Options Considered:**
  1. Keep both `us` and `latam` layouts and switch constantly.
  2. Build a custom accent table inside SmartComplete.
  3. Keep XKB strictly `us` (removing `latam`), clear `AltTriggerKeys`, keep `ActiveByDefault=True`, and forward `Multi_key` / dead keys into Fcitx5's native `instance_->processComposeString()` API.
- **Decision:** Option 3 — implemented `handle_compose()` in `src/engine/engine.cpp` using Fcitx5's built-in compose engine (`processComposeString`, `isComposing`, `resetCompose`), plus live config updates (`~/.config/omarchy/keyboard-layouts` → `XKBLAYOUT=us`, `~/.config/fcitx5/config` → `ActiveByDefault=True` and empty `AltTriggerKeys`).
- **Why / Trade-offs:** Reusing Fcitx5's native XCompose respects every sequence in the user's `~/.XCompose` (both accents and custom macros) with zero reimplementation. Keeping a single US layout eliminates layout-switching surprises — Spanish words are handled by accent-insensitive prediction (ADR-007) and `Shift+CapsLock` compose sequences.
- **Outcome:** Committed at `9ec8889`. Both accents and custom `<Multi_key>` macros work reliably on a US keyboard.

---

## ADR-006: Privacy & Reliability Guards

- **Context:** Live testing showed the suggestion bar disappearing unexpectedly in webmail/chat apps and shortcuts occasionally leaking letters into the prediction buffer.
- **Root Causes Found:**
  1. Many apps set `CapabilityFlag::Sensitive` on inputs with `autocomplete="off"` — our old `is_protected_field()` treated `Sensitive` identically to `Password`, hiding the entire popup.
  2. `Super` shortcuts (e.g., Hyprland window bindings) weren't in the `Ctrl`/`Alt` flush-and-pass-through guard, so letters leaked into `buffer_`.
  3. Blocklist prefix matching allowed the 2-char terminal entry `"st"` to match unrelated programs like `"steam"` or `"studio"`.
- **Decision:**
  - Split `is_protected_field()` into:
    - `is_bypass_field()` (`Url | Password`) → full bypass (no popup, no buffer, no AI).
    - `is_sensitive_field()` (`Sensitive`) → show **Tier 1 offline suggestions only**; never learn words, store context, or send text to Tier 2 AI.
  - Add `KeyState::Super`, `Super_L`, and `Super_R` to shortcut flush/pass-through handling.
  - Restrict blocklist prefix matching to entries with length `>= 4` chars (exact match only for shorter entries like `"st"`).
  - Add env-gated `LINUXCOMPLETE_DEBUG=1` once-per-IC bypass logging.
- **Why / Trade-offs:** Preserves strong privacy guarantees (passwords, URLs, and sensitive fields never hit disk or any AI endpoint) while restoring helpful offline suggestions in ordinary chat/mail fields. Note: intentional blocklist entries such as `antigravity`, `ghostty`, `nvim`, and `vim` still disable SmartComplete inside those apps.
- **Outcome:** Committed at `ad64544` and covered by `blocklist_test` and `engine_phase2_regression`.

---

## ADR-007: Bilingual EN/ES Tier 1 Without Layout Switching

- **Context:** Typing both English and Spanish on a US keyboard requires either constant layout switching (annoying) or typing unaccented ASCII (`manana`, `informacion`, `espanol`) and manually fixing accents later.
- **Options Considered:**
  1. Require separate Fcitx5 profiles per language.
  2. Rely solely on the LLM (Tier 2) to add Spanish accents.
  3. Add UTF-8 diacritic folding and accent-insensitive Trie branching in Tier 1, loading curated EN + ES assets together (`"languages": ["en", "es"]`).
- **Decision:** Option 3:
  - Added Spanish diacritic folding (`á/é/í/ó/ú/ü/ñ`) in `src/predictor/text_utils.cpp`.
  - Added accent-insensitive branching in `Trie::search()` (`a→á`, `e→é`, `i→í`, `o→ó`, `u→ú,ü`, `n→ñ`) and `std::max` frequency retention in `Trie::insert()`.
  - Added `Language::Spanish` and curated assets: `data/dict/es_ES.txt` (576 words), `data/frequency/es_freq.txt`, `data/ngram/es_bigrams.txt` (200 entries), and `data/ngram/es_phrases.txt` (59 entries).
- **Why / Trade-offs:** Instant (`< 5 ms`), offline, zero battery overhead, and works naturally when switching languages mid-sentence (`manan` → `mañana`, `buenos ` → `días`). Using `std::max` avoids lowering shared word frequencies when two language dictionaries contain the same spelling.
- **Outcome:** Committed at `ad64544`; verified alongside English data regression tests (`74,648` combined words loaded, 18/18 CTest passing).

---

## ADR-008: Dedicated Intel NPU Loopback Server Over `omarchy-local-ai`

- **Context:** The target laptop has an Intel Core Ultra 7 258V (Lunar Lake) with **Intel NPU 4** (`/dev/accel/accel0`), Intel Arc 140V GPU, and 32 GB RAM. We wanted low-power local generative continuations that other local tools/agents could also reuse.
- **Options Considered:**
  1. Reuse Omarchy's built-in `omarchy-local-ai`.
  2. Run `llama.cpp` / Ollama on the CPU or Intel Arc 140V GPU.
  3. Run a dedicated lightweight OpenVINO GenAI server on the **Intel NPU 4** exposing standard OpenAI HTTP on `127.0.0.1:11439`.
- **Decision:** Option 3 — `scripts/npu_autocomplete_server.py` (stdlib `ThreadingHTTPServer`, 0% idle polling, `--idle-unload-seconds`, managed by `systemd --user` with `Nice=5`, `CPUQuota=100%`, `MemoryMax=2000M`).
- **Why / Trade-offs:**
  - `omarchy-local-ai` only allowed GPU/accelerator devices (`render`/`kfd`/`cdi-nvidia`/`infiniband`, not `/dev/accel/accel0` NPU), and its only text recipe for `intel-arc-140v` (`inkling-2-mini-llamacpp`) required ~20 GiB load and ~1.27 s TTFT — far too heavy and battery-hungry for keystroke autocomplete.
  - A dedicated NPU server uses **953 MiB RAM**, serves warm completions in **89–210 ms**, keeps the power-efficient NPU active instead of waking the GPU, and speaks standard OpenAI HTTP (`/health`, `/v1/models`, `/v1/completions`, `/v1/chat/completions`) so scripts and local agents can share it.
- **Outcome:** Live on `127.0.0.1:11439` (`smartcomplete-npu.service`).

---

## ADR-009: Model Selection — `llama-3.2-1b-npu-ov` Over `Qwen2-0.5B-Instruct-int4-ov`

- **Context:** We initially targeted `OpenVINO/Qwen2-0.5B-Instruct-int4-ov` (~380 MB) because of its tiny footprint.
- **What Happened:** On Lunar Lake NPU 4 (`NPU40XX`, 6 tiles), VPUX compilation failed twice:
  1. `MultiClusterStrategyAssignment Pass failed: Shape [1, 1, 7, 1], num_clusters = 6` — Qwen2-0.5B's 14 attention heads cannot split cleanly across 6 NPU tiles.
  2. Even with `NPU_TILES=2`, `Unsupported DynamicDequantizeOp configuration: inElemType=!quant.uniform<u4:f16>` — asymmetric unsigned 4-bit quantization is unsupported on `NPU40XX`.
- **Decision:** Switch to `llmware/llama-3.2-1b-instruct-npu-ov` (32 query heads / 8 KV heads, **symmetric channel-wise INT4**, `group_size=-1`, `sym=true`), and delete the incompatible Qwen2 weights.
- **Why / Trade-offs:** Designed specifically for Intel NPU 4 hardware constraints: clean tile divisibility, native symmetric INT4 dequantization, strong bilingual EN/ES quality, and still under 1 GiB RAM at runtime (953 MiB) with **1.08s** warm-cache load time.
- **Outcome:** Compiles and executes reliably on `/dev/accel/accel0`.

---

## ADR-010: Isolated `uv` Python 3.12 Venv With Intel's AVX2 `openvino-genai` Wheel

- **Context:** Arch's `omarchy/openvino-genai` package ships only `/usr/lib/libopenvino_genai_c.so` (C ABI, no Python module). Even after writing a `ctypes` wrapper (`OpenVinoGenAiC`), `extra/openvino-intel-npu-plugin 2026.4.1-2` threw during `generate()`:
  ```
  build/src/plugins/intel_npu/src/plugin/cross-compiled/ANY/util_xarch.cpp:1538:
  AVX2 support is necessary but it's not enabled!
  ```
  Arch compiles the plugin for generic `x86_64` without `-mavx2`, breaking NPU inference even though Core Ultra 7 258V supports AVX2.
- **Options Considered:**
  1. Fall back to CPU inference (`p50 = 230 ms`, cold `1.37 s`, higher CPU wakeups/battery use).
  2. Maintain a custom Arch PKGBUILD compiled with `-mavx2`.
  3. Provision an isolated Python 3.12 venv via `uv` (`~/.local/share/smartcomplete/venv`) with Intel's official AVX2-enabled PyPI wheel (`openvino-genai`), keeping `OpenVinoGenAiC` as a fallback.
- **Decision:** Option 3 — implemented in `scripts/npu_autocomplete_server.py` (`OpenVinoGenAiPy` preferred, `OpenVinoGenAiC` fallback), `scripts/smartcomplete-npu.service`, and `scripts/setup-npu-backend.sh`.
- **Why / Trade-offs:** Reproducible, fast to install (~12 s via `uv`), leaves system Python and Arch packages untouched, and receives upstream Intel OpenVINO updates directly (verified with `openvino-genai==2026.5.1.0`). System packages `intel-npu-driver` and `intel-npu-compiler` are still used for the kernel/Level Zero driver stack; Arch's `openvino`, `openvino-genai`, and `openvino-intel-npu-plugin` (~150 MiB) are no longer required.
- **Outcome:** Committed at `65077f5`. Eliminated the AVX2 crash completely; real NPU inference runs cleanly (`p50 = 161.7 ms`, `p95 = 297.4 ms`, warm `89.4–210.5 ms`).

---

## ADR-011: Continuation Prompt Wrapper & Chat-Template EOS Stopping

- **Context:** `Llama-3.2-1B-Instruct` is chat-tuned. Raw `/v1/completions` strings with the default chat template produced conversational replies (`"It seems like you're excited to see me."`). We compared four strategies directly on the NPU:
  1. **Raw (chat template on):** chatty replies, `157–607 ms`.
  2. **Raw (`apply_chat_template=False`, trailing space stripped):** natural continuations, but consistently **`230 ms`** (ran until hitting `max_new_tokens=8` every time) and occasionally drifted languages on short 2-word prompts.
  3. **Few-shot / Llama-3 system header:** slower (`210–250 ms`) and echoed or drifted.
  4. **Concise `PLAIN_CONT` wrapper** (`Continue this phrase with the next 1-3 words only (same language, no quotes):\n<context>`) with chat template on + echo stripping: **`86.6–205.7 ms`** and accurate EN/ES continuations.
- **Decision:** Use the concise `PLAIN_CONT` wrapper inside `InferenceBackend.complete()` (with left-trimming to keep prompts safely under `MAX_PROMPT_LEN=128`) plus `_clean_continuation()` to strip surrounding quotes or echoed prefixes. Add `_raw_generate()` so `/v1/chat/completions` stays unwrapped.
- **Why / Trade-offs:** Because the instruct model recognizes the short prompt, it emits its end-of-turn token (`<|eot_id|>`) immediately after 1–3 words instead of generating all `max_new_tokens`. Fewer tokens generated = **lower latency AND lower battery draw**.
- **Outcome:** Committed at `65077f5`. Live benchmark:
  - `'I will see you '` → `'there'` (`89.4 ms` warm)
  - `'Looking forward to '` → `'the holiday'` (`113.9 ms` warm)
  - `'Buenos días, ¿cómo '` → `'estás?'` (`138.7 ms` warm)
  - `'Nos vemos '` → `'todos los días'` (`210.5 ms` warm)
  - `/v1/chat/completions`: `"Reply with one word: pong"` → `"Pong"`

---

## ADR-012: Corpus-Calibrated Bilingual Data, QWERTY Autocorrect, `Backspace` Undo & Personal Bigram Weighting

- **Context:** Live bilingual typing exposed three concrete quality gaps:
  1. Spanish Tier 1 only had 576 words and 200 bigrams, leaving almost all Spanish work to the 1B LLM.
  2. English frequency data had 73,792 words stuck at `freq=1` (filtered out by `min_candidate_score=50`) **and** 218 legacy entries stuck at artificially low scores (`hello 250`, `tomorrow 160`, `open 24`, `always 42`) while newly imported corpus words scaled up to `4500`.
  3. Automatic `Space` autocorrect only handled 6 hardcoded English contraction rules (`dont`, `i am`, etc.), and upstream `filter_candidates()` dropped non-prefix typo corrections (`teh`→`the`, `recieve`→`receive`).
- **Decision:**
  1. **Corpus-calibrated EN/ES data (`scripts/build_bilingual_data.py`):**
     - Added top ~25,000 log-scaled words from FrequencyWords 2018 (`en_50k.txt`, `es_50k.txt`) to `data/frequency/en_freq.txt` (25,328 entries; upgrading 218 legacy low scores via `max(existing, corpus_score)`), `data/dict/es_ES.txt` (25,001 entries), and `data/frequency/es_freq.txt` (25,002 entries).
     - Expanded `data/ngram/es_bigrams.txt` from 201 to 501 everyday conversational Spanish bigrams.
     - Blocked 2,670 dominant unaccented Spanish misspellings (e.g., `tambien`, `informacion`, `espanol`) from entering `es_ES.txt` so they remain eligible for unambiguous auto-accenting, while keeping all ambiguous pairs (`esta`, `si`, `mas`, `como`, `que`, `solo`, `tu`, `el`, `mi`, `se`, `de`, `te`) untouched.
  2. **QWERTY-weighted `AutoCorrector` (`src/predictor/autocorrect.{h,cpp}`):**
     - Indexed top 45,000 high-frequency words (`freq >= 60`) into length buckets plus 3,928 unambiguous accent restorations.
     - Weighted costs: diacritic base match `0.15`, doubled-letter insert/delete `0.55`, adjacent QWERTY substitution `0.65`, adjacent transposition `0.75`, general edit `1.0`. Setting doubled-letter cost (`0.55`) below QWERTY adjacency (`0.65`) fixed real collisions like `helo` → `hello` (instead of `hell`, where `o`/`l` sit vertically adjacent).
     - Strict safety gate skips `< 3` codepoints, ALL-CAPS acronyms (`API`, `NPU`), `mixedCase`, digits/symbols, valid words, and `never_autocorrect_` entries.
     - Fixed `text_utils::match_case_to_buffer()` to preserve leading uppercase (`Teh` → `The`, `Manana` → `Mañana`).
  3. **Popup visibility & immediate `Backspace` undo (`src/engine/engine.{h,cpp}`):**
     - Added `Candidate::is_correction` so `filter_candidates()` and `update_candidates()` show same-length/non-prefix corrections (`teh` → `the`, `recieve` → `receive`).
     - Added `PendingAutocorrectUndo` so pressing `Backspace` immediately after an autocorrected `Space` reverts to the exact original text (via `SurroundingText`), adds the word to `~/.local/share/linuxcomplete/user/never_autocorrect.txt`, learns it as a valid user word, and saves immediately.
  4. **Personal learning weight calibration (`src/predictor/predictor.cpp`):**
     - Raised `user_ngram_` weight from `6` → `500` (and `previous_word_` from `4` → `120`). Because `system_ngram_` uses `score * 12` (`~940 * 12 = 11,280`) while `user_ngram_.learn()` adds `+10` per use, weight `500` means 1–2 uses boost strongly without hijacking and **3 uses (`15,000`) cleanly outrank default bigrams**.
     - Added periodic autosave every 25 completed words and common Spanish sentence starters (`hola`, `buenos`, `buenas`, `gracias`, etc.).
- **Why / Trade-offs:** Deterministic `< 2 ms` Tier 1 autocorrect fixes everyday English and Spanish typos and missing accents immediately on `Space` without waiting on or trusting an LLM to rewrite valid words. Instant `Backspace` undo ensures false positives are fixed in one keystroke and never happen twice.
- **Outcome:** `feat/phase5a-autocorrect-and-learning`; **19/19 CTest passed (100%) in 22.51 sec**, zero compiler warnings (`94,607` combined dictionary words, `45,000` indexed autocorrect words, `3,928` unambiguous accents).

---

## ADR-013: Phase 5B — Base Causal Model (`Llama-3.2-1B` Symmetric INT4) + Confidence Gating + Language Filter

- **Context:** Even with the concise `PLAIN_CONT` prompt wrapper (ADR-011), `Llama-3.2-1B-Instruct` still produced chat-tuned quirks (`"Espero que tengas un día perfectamente"`, `"helping me with my math problems"`), lacked confidence gating (so weak guesses appeared in the popup), and risked language drift on short 2-word prompts.
- **Options Considered:**
  1. Keep `llmware/llama-3.2-1b-instruct-npu-ov` with stricter prompting.
  2. Export an ungated **base** causal LM (`unsloth/Llama-3.2-1B`, 32/8 heads matching `NPU40XX` tile geometry) to symmetric channel-wise INT4 OpenVINO IR (`--weight-format int4 --sym --group-size -1 --ratio 1.0`) and run in raw continuation mode (`apply_chat_template=False`).
- **Decision:** Option 2 + Phase 5B-1 safeguards in `scripts/npu_autocomplete_server.py`:
  - **Model:** Exported `unsloth/Llama-3.2-1B` (`744M` on disk: `112/114` layers `int4_sym` per-channel, `1/114` `int8_asym` embeddings). Pinned `torch==2.8.0+cpu` in the temporary export venv because `torch>=2.16` removed `torch.jit.trace` required by `optimum-intel`.
  - **Decoding:** `--prompt-mode raw`, `--max-completion-tokens 4`, `repetition_penalty=1.1`, `_trim_raw_continuation()` stopping cleanly at punctuation/newlines and capping at 1–3 words.
  - **Confidence gating:** `--min-confidence 0.16` using `openvino_genai.DecodedResults.scores` (`logprobs=1`), staying silent (`""`) when unsure (gated French `"à l'Univers"`, `"audiovisualidad de"`, `"un desprecio"`, `"\nThe following is"`).
  - **Language consistency + meta filter:** Rejects obvious EN/ES drift on clear trailing prompts (unless confidence `>= 0.75`) and chatty refusals.
- **A/B Benchmark on Live Intel NPU 4 (40 synthetic EN/ES prompts, `scripts/eval_npu_completions.py`):**

| Metric | Instruct (`5B-1`, `max_tok=10`, `min_conf=0.15`) | Base (`5B-2`, `raw`, `max_tok=4`, `min_conf=0.16`) |
|---|---|---|
| **Latency `p50`** | `123.0 ms` | **`112.0 ms`** (-11.0 ms) |
| **Latency `p95`** | `233.0 ms` | **`132.1 ms`** (-100.9 ms) |
| **Answered** | `28 / 40 (70.0%)` | **`30 / 40 (75.0%)`** |
| **Wrong-lang drift** | `0 / 40` | **`0 / 40`** |
| **Confidence median** | `0.196` | **`0.218`** |
| **RAM (`MemoryCurrent`)** | `953 MiB` | `954 MiB` |

- **Why / Trade-offs:** Base model predicts natural next words directly with **101 ms tighter p95 tail latency** and better English/phrase phrasing, while confidence gating silences weird web-text hallucinations automatically. Trade-off: if `/v1/chat/completions` is used heavily for assistant chat, keep an instruct model configured separately.
- **Outcome:** Live on `127.0.0.1:11439` (`smartcomplete-npu.service`), old instruct weights & stale 17 MiB `.blob` deleted, `/tmp/ov-export-venv` & HF download cache cleaned.

---

## ADR-014: Phase 5C — Opt-In PII-Scrubbed Local Corpus Collector & LoRA-to-OpenVINO INT4 Pipeline

- **Context:** After Phase 5A (corpus bilingual data + QWERTY autocorrect + personal bigrams) and Phase 5B (base `Llama-3.2-1B` INT4 on Intel NPU 4 with confidence/language filtering), the final layer of personalization is adapting the model's weights to a user's own phrasing style across English, Spanish, and Spanglish.
- **Decision:**
  1. **Opt-in `CorpusCollector` (`src/predictor/corpus_collector.{h,cpp}`):**
     - **Disabled by default** (`collect_training_data = false` in repo `config/linuxcomplete.conf` and `PredictorConfig`).
     - When enabled, writes JSONL (`{"text": "..."}`) exclusively to `~/.local/share/smartcomplete/training/corpus.jsonl` with directory mode **`0700`** and file mode **`0600`**.
     - Double-guarded privacy: engine clears the pending sentence without recording on `Password`, `Url`, `Sensitive`, blocklisted apps, `Ctrl`/`Alt`/`Super` shortcuts, and cursor jumps. Scrubber rejects `< 20` chars, `< 4` alphabetic words, control chars, emails (`@`), URLs, local paths, secret/API-key prefixes (`sk-`, `ghp_`, `aiza`, `bearer `), long mixed alphanumeric tokens (`>= 24` chars), and `>= 4` consecutive digits.
     - Deduplicates consecutive identical sentences and caps at `50,000` lines.
  2. **LoRA fine-tuning & merge (`scripts/train_lora.py`):**
     - Mirrors the PII scrubber as a second safety net, supports `--import-text` for bootstrapping from local `.txt`/`.md` files, and provides `--dry-run` (stdlib-only, no PyTorch required) to check sample count, EN/ES ratio, and readiness vs `--min-samples` (`500`).
     - Trains attention projections (`q_proj`, `k_proj`, `v_proj`, `o_proj`, `r=8`, `lora_alpha=16`) on `unsloth/Llama-3.2-1B` and merges via `merge_and_unload()`.
  3. **End-to-end NPU export (`scripts/export_lora_npu.sh`):**
     - Uses an ephemeral `uv` Python 3.12 venv (`torch==2.8.0+cpu`, auto-cleaned via `trap`), exports symmetric channel-wise INT4 (`--sym --group-size -1 --ratio 1.0`) to `~/.local/share/smartcomplete/models/llama-3.2-1b-personal-npu-ov`, and smoke-tests on Intel NPU 4.
     - Keeps `llama-3.2-1b-base-npu-ov` untouched for instant rollback and side-by-side A/B evaluation (`scripts/eval_npu_completions.py`).
- **Why / Trade-offs:** Keeps privacy strictly local and opt-in, avoids ever committing personal text or weights, and makes periodic model personalization reproducible in one command.
- **Outcome:** **21/21 CTest passed (100%) in 23.39 sec**, zero compiler warnings.
