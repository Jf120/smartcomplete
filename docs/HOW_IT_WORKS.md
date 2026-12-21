# How SmartComplete Works (Learning Guide)

This guide explains the full SmartComplete stack from first principles — from the moment your finger presses a physical key to when a suggestion appears or an Intel NPU predicts your next 1–3 words. Use it to learn how Linux input methods, C++ data structures, async networking, and local AI on an NPU fit together.

---

## 1. The Big Picture

Every keystroke travels through two prediction tiers designed around one rule: **never make the user wait to type**.

```mermaid
flowchart LR
    K["Keypress (US keyboard)"] --> H["Hyprland / Wayland"]
    H --> F["Fcitx5 Daemon"]
    F --> E["SmartComplete Engine\n(src/engine/)"]
    E -->|"Shift+CapsLock / dead key"| XC["Fcitx5 Native XCompose\n(~/.XCompose)"]
    E -->|"Ctrl/Alt/Super or Url/Password"| APP["Active Application"]
    E -->|"Sync (< 5 ms)"| T1["Tier 1 Predictor (C++)\nTrie · Bigrams · Phrases\nGrammar · Typos · Emoji"]
    T1 --> POP["Candidate Popup"]
    E -->|"Async (debounced ~90 ms)"| CB["Rolling Context Buffer\n(~150 UTF-8 chars)"]
    CB -->|"libcurl HTTP/1.1 keep-alive"| NPU["Local NPU Server\n127.0.0.1:11439\nOpenVINO GenAI"]
    NPU -->|"scheduleWithContext()"| POP
    POP -->|"Tab accepts"| APP
```

- **Tier 1 (offline, instant, `< 5 ms`):** Runs in-process in C++17. Handles word completions, accent-insensitive Spanish (`manana` → `mañana`), next-word bigrams, common phrases, grammar rules, typos, emoji shortcodes, and personal learning.
- **Tier 2 (optional, async, `~90–210 ms`):** Runs out-of-process on your **Intel NPU 4** (or any OpenAI-compatible endpoint). Uses the last ~150 characters of context to predict natural 1–3 word continuations without blocking typing.

---

## 2. Layer 1 — The Linux Input Stack

### What each component does

| Layer | Technology | Role |
|---|---|---|
| **Display server / Compositor** | Wayland + Hyprland | Receives raw keyboard hardware events from the kernel (`libinput`) and routes them to the focused window. |
| **Keyboard layout map** | XKB (`us`) | Maps physical scan codes to logical keysyms (e.g., key `A` → `a`, `Shift+CapsLock` → `Multi_key`). |
| **Compose sequences** | XCompose (`~/.XCompose`) | Turns multi-key sequences like `Multi_key` + `'` + `e` into `é`, or `Multi_key` + `Space` + `n` into a custom macro. |
| **Input Method Framework** | Fcitx5 | Sits between Wayland and applications so plugins (like SmartComplete, Japanese/Chinese IMEs, etc.) can inspect keystrokes, draw candidate popups, and commit text. |
| **Addon** | SmartComplete (`src/engine/`) | Implements Fcitx5's `InputMethodEngine` interface. |

### Key Fcitx5 concepts in this repo

- **`InputContext` (`ic`):** Represents one focused text field in an app. Fcitx5 passes it on every key event so we can inspect:
  - `ic->program()` — which app has focus (used for the terminal/editor blocklist).
  - `ic->capabilityFlags()` — hints from the app such as `Password`, `Url`, or `Sensitive`.
- **`KeyEvent`:** Contains the keysym (`key.sym()`), modifier flags (`Ctrl`, `Alt`, `Super`, `Shift`), and release flag. Returning `event.filterAndAccept()` consumes the key; leaving it unaccepted lets the app handle it normally.
- **`CandidateList`:** The floating suggestion bar drawn by Fcitx5 near the cursor.
- **`EventDispatcher`:** Fcitx5's main event loop is **single-threaded**. Background threads must never mutate the UI directly — instead, Tier 2 posts a callback using `instance_->eventDispatcher().scheduleWithContext(ic->watch(), ...)` so updates run safely on the main thread (and silently no-op if the text field was already closed).
- **`handle_compose()` (`src/engine/engine.cpp`):** Forwards `Multi_key` (`Shift+CapsLock`) and dead keys into Fcitx5's built-in `processComposeString()`. That's why accents and `~/.XCompose` macros work natively without switching away from the US layout.

---

## 3. Layer 2 — Tier 1 Offline Predictor (`< 5 ms`)

All Tier 1 logic lives in `src/predictor/` and runs synchronously in C++17 with zero network calls.

### 3.1 Prefix Trie with Accent-Insensitive Branching (`trie.{h,cpp}`)
A **Trie** (prefix tree) stores words character-by-character so looking up every word starting with `prog` takes time proportional to the prefix length rather than scanning all 74,648 words.

To support Spanish on a US keyboard without switching layouts, `Trie::search()` branches on folded UTF-8 equivalents during traversal:
- `a` explores both `a` and `á`
- `e` explores both `e` and `é`
- `i` explores both `i` and `í`
- `o` explores both `o` and `ó`
- `u` explores `u`, `ú`, and `ü`
- `n` explores both `n` and `ñ`

So typing `manan` finds `mañana`, `espan` finds `Español`, and `informac` finds `información` automatically. When two dictionaries share the same spelling, `Trie::insert()` retains `std::max(old_freq, new_freq)` so a low-count entry never overwrites a high-count one.

### 3.2 Text Normalization (`text_utils.{h,cpp}`)
`fold_for_matching()` converts UTF-8 accented Latin characters to plain ASCII equivalents for comparison while keeping the **original accented display string** when committing to the app. Case matching preserves capitalization (e.g., `Manan` → `Mañana` at the start of a sentence).

### 3.3 Other Tier 1 Strategies

| Strategy | File | How it works |
|---|---|---|
| **Bigrams** | `ngram.{h,cpp}` | Hash map of `previous_word -> [(next_word, frequency)]`. Fires immediately after pressing `Space`. Personal bigrams (`user_ngram_`, weight `500`) overtake generic system bigrams (`weight 12`) after 3 uses. |
| **Phrases** | `phrase.{h,cpp}` | Multi-word triggers like `looking forward` → `to hearing from` or `buenos` → `días`. |
| **Grammar rules** | `grammar_rules.{h,cpp}` | O(1) hash-indexed contextual rules loaded from `data/` (no hardcoded rules in C++). |
| **Typo correction & AutoCorrect** | `autocorrect.{h,cpp}` | Length-bucketed **QWERTY-weighted Damerau-Levenshtein** distance + unambiguous Spanish accent restoration. Runs on `Space` (and feeds the popup via `is_correction`), with strict safety gates and immediate `Backspace` undo. |
| **Emoji shortcodes** | `emoji.{h,cpp}` | `:smile` → 😊 across 303 entries. |
| **Personal learning** | `predictor.cpp` | Counts accepted words & bigrams, autosaves every 25 words, and persists `never_autocorrect.txt` immediately whenever you undo an autocorrect. |

### 3.4 How Automatic Autocorrect Works (`autocorrect.{h,cpp}`)
Instead of asking an LLM to rewrite what you typed (slow and prone to hallucinating valid words), SmartComplete runs a deterministic C++17 corrector in `< 2 ms` when you press `Space`:
1. **Safety gate:** Immediately skips words under 3 characters, ALL-CAPS acronyms (`API`, `NPU`), `camelCase`, words with digits/symbols, anything in `never_autocorrect.txt`, or words already valid in EN, ES, or your personal dictionary.
2. **Unambiguous accent restoration:** Restores missing Spanish accents (`tambien`→`también`, `manana`→`mañana`, `informacion`→`información`, `espanol`→`español`) *only* when the ASCII spelling isn't a separate valid word — ambiguous pairs like `esta`/`está`, `si`/`sí`, `mas`/`más`, `como`/`cómo`, and `que`/`qué` are never blindly rewritten.
3. **QWERTY-weighted Damerau-Levenshtein distance:** Compares against length-bucketed high-frequency candidates with realistic typing costs:
   - Same base letter / accent (`a`↔`á`, `n`↔`ñ`): **`0.15`**
   - Doubled-letter insert/delete (`helo`→`hello`, `mispelling`→`misspelling`): **`0.55`**
   - Adjacent QWERTY key substitution: **`0.65`**
   - Adjacent transposition (`teh`→`the`, `porqeu`→`porque`, `recieve`→`receive`): **`0.75`**
   - Other edits: **`1.0`**
4. **Immediate `Backspace` undo:** If an autocorrection ever guesses wrong, pressing `Backspace` right away reverts to the exact original text (via Fcitx5 `SurroundingText`), adds the word to `~/.local/share/linuxcomplete/user/never_autocorrect.txt`, learns it, and saves immediately.

### 3.5 Data-Driven Bilingual Design
English (`data/dict/en_US.txt`, `en_freq.txt` — 25,328 calibrated entries, `en_bigrams.txt`, `en_phrases.txt`) and Spanish (`data/dict/es_ES.txt` — 25,001 words, `es_freq.txt`, `es_bigrams.txt` — 501 conversational bigrams, `es_phrases.txt`) are loaded together (`94,607` combined Trie words) when `"languages": ["en", "es"]` is set. Regenerate reproducibly with `scripts/build_bilingual_data.py`.

---

## 4. Layer 3 — Tier 2 Async Context & Networking

Lives in `src/predictor/context_buffer.{h,cpp}` and `src/predictor/ai_reranker.{h,cpp}`.

### 4.1 Rolling UTF-8 Context Buffer (`RollingContextBuffer`)
LLMs predict much better when they know the preceding sentence, not just the current word. `RollingContextBuffer` keeps the last ~150 characters:
- **UTF-8 safe:** Counts **codepoints**, not raw bytes, so multi-byte characters like `ñ`, `é`, or emoji are never sliced in half.
- **Word-boundary trimming:** Drops oldest complete words rather than chopping the first word mid-syllable.
- **Synced with editing:** Supports `pop_char()` on Backspace and `replace_suffix()` when a candidate is accepted. Cleared on password/URL/sensitive fields and focus changes.

### 4.2 Why Persistent `libcurl` + Debounce + Generation Counters?
Three classic systems techniques keep async autocomplete snappy and bug-free:

1. **Debounce (`ai_debounce_ms`, default `90–100 ms`):** If you're typing fast (e.g., 10 keys/sec), waiting 90 ms after the *last* keystroke avoids wasting NPU cycles on intermediate prefixes you'll immediately overwrite.
2. **Persistent HTTP/1.1 Keep-Alive (`libcurl`):** Reusing one TCP socket (or Unix domain socket via `CURLOPT_UNIX_SOCKET_PATH`) skips process-spawning (`fork/exec`) and TCP handshake overhead on every request. Setting `CURLOPT_NOPROXY` ensures proxy environment variables never intercept `127.0.0.1`.
3. **Monotonic Generation Counter + Mid-Flight Cancellation:**
   - Every keystroke and arrow key increments a `std::atomic<uint64_t> generation_`.
   - `libcurl`'s `CURLOPT_XFERINFOFUNCTION` callback checks if `my_gen != current_gen` and aborts obsolete HTTP transfers immediately.
   - Even if a response finishes right as you press another key, the UI callback discards it if its generation number is stale.

```text
User types "See y"  (gen=10) ──[debounce 90ms]──► POST /v1/completions (gen=10)
User types "o"      (gen=11) ──► cancels gen=10 in-flight!
User pauses 90ms    (gen=11) ──► POST /v1/completions (gen=11) ──► UI updates (gen matches!)
```

### 4.3 Two Tier 2 Modes
- **`"rerank"`:** Asks the model to re-order Tier 1 candidates based on sentence context.
- **`"generate"` (Hex-style):** Calls OpenAI-compatible `POST /v1/completions` and turns the result into progressive 1–3 word suggestions (e.g., `"there"`, or `"todos"`, `"todos los"`, `"todos los días"`), deduplicated and placed ahead of Tier 1 candidates — even if Tier 1 returned zero hits.

---

## 5. Layer 4 — Local AI on Intel NPU 4 (OpenVINO GenAI)

Lives in `scripts/npu_autocomplete_server.py`, `scripts/smartcomplete-npu.service`, and `scripts/setup-npu-backend.sh`.

### 5.1 What is an NPU (and why use it instead of CPU/GPU)?

| Processor | Best at | Autocomplete trade-off |
|---|---|---|
| **CPU** | General branching logic, Tier 1 Trie | Wakes high-power cores on every pause; higher battery drain; ~230 ms p50 for 1B LLM. |
| **Integrated GPU (Arc 140V)** | Large batch throughput, graphics, big models | High memory/power envelope for a background typing helper (e.g., `omarchy-local-ai`'s `inkling-2-mini` uses ~20 GiB). |
| **NPU (Intel NPU 4, Lunar Lake)** | Small/medium matrix math at very low watts | Built specifically for always-on, low-power AI inference. Runs `llama-3.2-1b-npu-ov` in **953 MiB RAM** at **89–210 ms warm**. |

### 5.2 The Intel NPU Software Stack on Linux

```text
npu_autocomplete_server.py  (Python 3.12 uv venv, HTTP server on 127.0.0.1:11439)
        │
        ▼
openvino-genai (2026.5.1.0, PyPI wheel — AVX2 enabled)
        │   handles tokenization, KV cache, sampling, chat templates
        ▼
OpenVINO Intel NPU Plugin  (compiles graph to NPU40XX instructions + caches .blob)
        │
        ▼
Intel Level Zero Driver (intel-npu-driver + intel-npu-compiler)
        │
        ▼
Linux kernel intel_vpu driver ──► /dev/accel/accel0  (render group / user rw ACL)
        │
        ▼
Intel NPU 4 silicon (6 compute tiles, Lunar Lake)
```

### 5.3 Key ML & OpenVINO Concepts Used Here
- **OpenVINO IR (`.xml` + `.bin`):** `.xml` describes the neural network's operations (graph topology); `.bin` holds the compressed weights.
- **INT4 Quantization (`group_size=-1`, `sym=true`):** Neural network weights normally take 16 bits (`FP16`, ~2.4 GB for 1.2B params). Symmetric channel-wise **INT4** packs each weight into 4 bits (~700 MB on disk, ~953 MiB in RAM), cutting memory bandwidth by 4×. NPU 4 (`NPU40XX`) requires *symmetric* INT4 (not asymmetric `u4:f16`), which is why `llmware/llama-3.2-1b-instruct-npu-ov` works while `Qwen2-0.5B-Instruct-int4-ov` failed to compile.
- **Static Shapes & `.blob` Caching:** Unlike CPUs, NPUs get peak speed by compiling the graph once for fixed maximum dimensions (`MAX_PROMPT_LEN=128`, `MIN_RESPONSE_LEN=16`). OpenVINO saves the compiled binary into `~/.cache/smartcomplete/openvino-npu-cache/*.blob` so subsequent startups skip compilation and load in **~1.08 seconds**.
- **Why the prompt wrapper speeds up inference:** Sending a short continuation instruction (`Continue this phrase with the next 1-3 words only (same language, no quotes):\n...`) lets an instruct-tuned model emit its stop token (`<|eot_id|>`) right after 1–3 words instead of generating all `max_new_tokens`. Fewer generated tokens = lower latency *and* lower power.
- **Why `uv` Python 3.12 + PyPI wheel:** Arch's `extra/openvino-intel-npu-plugin` is compiled without `-mavx2`, which crashes during NPU inference (`util_xarch.cpp:1538`). Installing Intel's official PyPI `openvino-genai` wheel inside an isolated `uv` venv gives AVX2-compiled plugins without modifying system libraries.

### 5.4 OpenAI-Compatible Wire Protocol
`npu_autocomplete_server.py` uses Python's standard-library `ThreadingHTTPServer` — no heavy frameworks — and exposes:
- `GET /health` — status, active device (`NPU`/`CPU`), backend (`openvino_genai_py`/`openvino_genai_c`), model name, loaded state.
- `GET /v1/models` — standard model list.
- `POST /v1/completions` — fast 1–3 word continuations (used by SmartComplete; strips echoed prefixes & stray quotes).
- `POST /v1/chat/completions` — standard chat format (unwrapped via `_raw_generate()`) so scripts, CLI helpers, or local agents can share the same NPU model.

---

## 6. Layer 5 — Privacy, Security & Battery Design

- **Loopback-only binding:** The server binds to `127.0.0.1:11439` — nothing is exposed to your LAN or the internet, and no typed text ever leaves your machine.
- **Field-level privacy:**
  - `Password` and `Url` fields bypass SmartComplete completely.
  - `Sensitive` fields (e.g., `autocomplete="off"` in webmail/forms) only use offline Tier 1; they never learn words, keep context, or query Tier 2 AI.
- **Idle power management:**
  - **Zero busy-polling:** When nobody is typing, the HTTP server blocks in the kernel waiting for a socket event (0% CPU).
  - **`--idle-unload-seconds 600`:** After 10 minutes idle, the model unloads to free RAM/power and reloads lazily (~1.08 s from cache) on the next request.
  - **Systemd resource guards:** `Nice=5` (yields CPU to foreground apps), `CPUQuota=100%`, and `MemoryMax=2000M`.

---

## 7. Technology Glossary & Where to Read the Code

| Concept / Tech | One-line explanation | Repo file |
|---|---|---|
| **Fcitx5 `InputMethodEngine`** | Plugin API that receives Wayland keystrokes and renders popups | [src/engine/engine.cpp](file:///home/jf120/Documents/projects/smartcomplete/src/engine/engine.cpp) |
| **XCompose / `Multi_key`** | Key-sequence composer for accents & custom macros (`Shift+CapsLock`) | [src/engine/engine.cpp](file:///home/jf120/Documents/projects/smartcomplete/src/engine/engine.cpp) |
| **JSON config + env overrides** | Runtime tuning loaded from `~/.config/linuxcomplete/linuxcomplete.conf` | [src/engine/engine_config.cpp](file:///home/jf120/Documents/projects/smartcomplete/src/engine/engine_config.cpp) |
| **Prefix Trie** | Tree structure for fast prefix lookups with EN/ES accent branching | [src/predictor/trie.cpp](file:///home/jf120/Documents/projects/smartcomplete/src/predictor/trie.cpp) |
| **QWERTY AutoCorrector** | Weighted Damerau-Levenshtein typo/accent fixer with `Backspace` undo | [src/predictor/autocorrect.cpp](file:///home/jf120/Documents/projects/smartcomplete/src/predictor/autocorrect.cpp) |
| **UTF-8 diacritic folding** | Maps `á/é/í/ó/ú/ü/ñ` to ASCII for matching while keeping accents | [src/predictor/text_utils.cpp](file:///home/jf120/Documents/projects/smartcomplete/src/predictor/text_utils.cpp) |
| **Rolling context buffer** | UTF-8-safe sliding window of ~150 recent characters | [src/predictor/context_buffer.cpp](file:///home/jf120/Documents/projects/smartcomplete/src/predictor/context_buffer.cpp) |
| **`libcurl` keep-alive & cancellation** | Persistent HTTP client with generation counter abort | [src/predictor/ai_reranker.cpp](file:///home/jf120/Documents/projects/smartcomplete/src/predictor/ai_reranker.cpp) |
| **OpenVINO GenAI NPU Server** | Loopback OpenAI-compatible HTTP server on Intel NPU 4 | [scripts/npu_autocomplete_server.py](file:///home/jf120/Documents/projects/smartcomplete/scripts/npu_autocomplete_server.py) |
| **`systemd --user` service** | Background daemon lifecycle, cgroup RAM/CPU limits, auto-restart | [scripts/smartcomplete-npu.service](file:///home/jf120/Documents/projects/smartcomplete/scripts/smartcomplete-npu.service) |
| **`uv` venv provisioning** | Reproducible isolated Python 3.12 + AVX2 wheel installer | [scripts/setup-npu-backend.sh](file:///home/jf120/Documents/projects/smartcomplete/scripts/setup-npu-backend.sh) |
| **Bilingual dictionaries & n-grams** | External wordlists, frequencies, bigrams, and phrases | `data/dict/`, `data/frequency/`, `data/ngram/` |
| **Unit & regression tests** | 18 CTest checks (C++ + Python mock server) | `tests/` |
