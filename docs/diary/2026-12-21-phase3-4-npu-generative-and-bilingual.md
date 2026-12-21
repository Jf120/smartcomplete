# 2026-12-21 — Bug Fixes, Phase 3 (Intel NPU Generative Tier 2), and Phase 4 (Bilingual EN/ES)

## Context

Following the Phase 2 XCompose fix (`9ec8889`), live testing revealed three UX/configuration issues plus a clear hardware constraint for Phase 3/4:
- Pressing `Super+I` or a lone `Shift_L` tap could silently switch SmartComplete off into `keyboard-us` (via `[Hotkey/AltTriggerKeys] 0=Shift_L`).
- Three engine bugs could hide suggestions or leak shortcuts:
  1. `CapabilityFlag::Sensitive` bypassed the popup completely (many webmail/chat/`autocomplete="off"` inputs set `Sensitive`).
  2. `Super` shortcuts leaked letters into `buffer_`.
  3. Blocklist prefix matching allowed 2-char `"st"` to match apps like `steam` or `studio`.
- On Intel Core Ultra 7 258V (Lunar Lake), `/dev/accel/accel0` (Intel NPU 4) is available, and `omarchy` / `extra` ship `openvino-genai`, `openvino-intel-npu-plugin`, `intel-npu-driver`, and `intel-npu-compiler`. Omarchy's built-in `omarchy-local-ai` only ships larger GPU/Vulkan agent recipes (e.g., `inkling-2-mini-llamacpp`, ~20 GiB load on Arc 140V) rather than a tiny always-ready NPU autocomplete model, so running a tiny INT4 bilingual model (`OpenVINO/Qwen2-0.5B-Instruct-int4-ov`, ~380 MB) on the NPU via an OpenAI-compatible loopback server gives the best battery life and lets other local tools reuse it.

## What We Decided

- **Live system fixes:**
  - Updated `~/.XCompose` macro `<Multi_key> <space> <n>` to `"Your Full Name"`.
  - Cleared `0=Shift_L` from `[Hotkey/AltTriggerKeys]` in `~/.config/fcitx5/config` (keeping `ActiveByDefault=True`) and restarted via `omarchy-restart-xcompose`.
- **SmartComplete bug fixes on `feat/phase3-4-npu-bilingual`:**
  - Split `is_protected_field()` into `is_bypass_field()` (`Url | Password` — full bypass) and `is_sensitive_field()` (`Sensitive` — still shows Tier 1 offline predictions, but never learns words, stores context, or calls Tier 2 AI).
  - Flush & pass through `Super` shortcuts alongside `Ctrl`/`Alt`.
  - Restrict blocklist prefix matching to entries `>= 4` characters (exact match for short names like `"st"`).
  - Add env-gated `LINUXCOMPLETE_DEBUG=1` once-per-IC bypass logging.
- **Phase 3 (Hex-style generative continuations + NPU server):**
  - Extend `AiReranker` / `AsyncAiReranker` with `mode = "generate"` (`ai_mode`, `ai_max_words`) hitting `/v1/completions` with progressive 1–3 word continuations, LRU caching, and deduplicated merging ahead of Tier 1 candidates (even when Tier 1 returns 0–1 candidates).
  - Add `scripts/npu_autocomplete_server.py` (stdlib `ThreadingHTTPServer` + `openvino_genai`, NPU-first with CPU fallback, idle-unload support, 0% idle polling, OpenAI-compatible `/health`, `/v1/models`, `/v1/completions`, `/v1/chat/completions` on `127.0.0.1:11439`), `scripts/smartcomplete-npu.service`, and `scripts/setup-npu-backend.sh`.
- **Phase 4 (Bilingual EN/ES Tier 1 without layout switching):**
  - Add Spanish UTF-8 diacritic folding in `text_utils::fold_for_matching()` and accent-insensitive branching in `Trie::search()` (`a→á`, `e→é`, `i→í`, `o→ó`, `u→ú,ü`, `n→ñ`), plus `std::max` frequency retention in `Trie::insert()`.
  - Add `Language::Spanish`, `languages = ["en", "es"]` config support, and curated `es_ES.txt` (576 words), `es_freq.txt`, `es_bigrams.txt` (200 entries), and `es_phrases.txt` (59 entries).

## What We Did

- Applied live fixes to `~/.XCompose` and `~/.config/fcitx5/config`, restarted via `/usr/share/omarchy/bin/omarchy-restart-xcompose`.
- Updated `src/engine/engine.{h,cpp}`, `src/engine/engine_config.cpp`, `config/linuxcomplete.conf`.
- Updated `src/predictor/{ai_reranker,dictionary,predictor,text_utils,trie}.{h,cpp}`.
- Created `scripts/npu_autocomplete_server.py`, `scripts/smartcomplete-npu.service`, `scripts/setup-npu-backend.sh`.
- Created `data/dict/es_ES.txt`, `data/frequency/es_freq.txt`, `data/ngram/es_bigrams.txt`, `data/ngram/es_phrases.txt`.
- Updated `tests/blocklist_test.cpp` and `tests/engine_phase2_regression.cpp`.
- Added `tests/phase3_phase4_regression.cpp` and `tests/npu_server_mock_test.py`, registered in `CMakeLists.txt`.

## What Worked

- Clean compile across all targets with zero new warnings.
- `linuxcomplete_english_data_regression` stayed 100% green alongside the new Spanish dictionary/bigrams/phrases.
- Bilingual accent-insensitive typing worked immediately (`manan`/`manana` → `Mañana`, `tambie` → `También`, `informac` → `Información`, `espan` → `Español`, `buenos ` → `días`, `muchas ` → `gracias`, `nos vemos ` → `mañana`).
- Phase 3 generative `/v1/completions` mode parsed progressive 1–3 word continuations, merged/deduplicated with Tier 1, fired with 0 Tier 1 hits, and cached cleanly.
- `scripts/npu_autocomplete_server.py --mock` passed `/health`, `/v1/models`, `/v1/completions` (EN & ES), and `/v1/chat/completions`.
- Full test suite: **18/18 passed (100%) in 7.96 sec**.

## What Didn't / Mistakes & Lessons

- Case-sensitive test helper `has_word()` in `phase3_phase4_regression.cpp` initially missed `"Mañana"`/`"También"`/`"Información"`/`"Español"` because `sentence_start_` was `true` on a fresh `Predictor`. Comparing via `text_utils::to_lower_ascii()` fixed the test immediately.
- `tests/npu_server_mock_test.py` hit `HTTP Error 400` in the sandbox because `urllib.request.urlopen()` respected `http_proxy` for `127.0.0.1`; switching to `urllib.request.build_opener(urllib.request.ProxyHandler({}))` fixed it cleanly.
- Note on live suggestion bar report: when testing inside `antigravity`, remember `antigravity` is explicitly listed in `~/.config/linuxcomplete/linuxcomplete.conf` under `disabled_programs_extend` — use Firefox, Omamail, or a text editor to see the SmartComplete candidate popup!

## Measured Metrics & Verification

- **Build & Test command:**
  ```bash
  cmake -B build -DCMAKE_INSTALL_PREFIX=/usr -DPython3_EXECUTABLE=/usr/bin/python3
  cmake --build build -j"$(nproc)"
  ctest --test-dir build --output-on-failure
  ```
- **Observed CTest result:** **18/18 passed (100%) in 7.96 sec** (loaded `74,648` bilingual words, `5,333` bigram heads, `296` phrase triggers, `303` emojis).
- **Live checks verified:**
  - `fcitx5-remote -n` → `linuxcomplete`
  - `hyprctl getoption input:kb_layout` → `us`
  - `~/.config/fcitx5/config` → empty `[Hotkey/AltTriggerKeys]`, `ActiveByDefault=True`
  - `~/.XCompose` → `<Multi_key> <space> <n> : "Your Full Name"`
- **Pending user action:** Run `sudo cmake --install build && systemctl --user restart omarchy-fcitx5.service` for the C++ updates, and run `./scripts/setup-npu-backend.sh` when ready to install OpenVINO NPU packages + download `Qwen2-0.5B-Instruct-int4-ov` (~380 MB) and benchmark real NPU p50/p95 latency.

## Live Intel NPU 4 Bring-Up & Benchmarks

- **Model switch (`Qwen2-0.5B-Instruct-int4-ov` → `llmware/llama-3.2-1b-instruct-npu-ov`):**
  - `Qwen2-0.5B-Instruct-int4-ov` failed VPUX compilation on Lunar Lake NPU 4 (`NPU40XX`, 6 tiles): 14 attention heads failed `MultiClusterStrategyAssignment`, and asymmetric `u4:f16` `DynamicDequantizeOp` is unsupported on `NPU40XX`.
  - Switched to `llmware/llama-3.2-1b-instruct-npu-ov` (32 query / 8 KV heads, symmetric channel-wise INT4 `group_size=-1`, `sym=true`). Compiled & loaded cleanly on NPU (`~4.4s` warm cache load).
- **Arch non-AVX2 `openvino-intel-npu-plugin` blocker & fix:**
  - Arch's `omarchy/openvino-genai` ships only `/usr/lib/libopenvino_genai_c.so` (C API, no Python bindings), and `extra/openvino-intel-npu-plugin 2026.4.1-2` is compiled without `-mavx2`, throwing during `generate()`:
    `build/src/plugins/intel_npu/src/plugin/cross-compiled/ANY/util_xarch.cpp:1538: AVX2 support is necessary but it's not enabled!`
  - Fixed by provisioning an isolated Python 3.12 venv via `uv` (`~/.local/share/smartcomplete/venv`) with Intel's official AVX2-enabled PyPI wheel (`openvino-genai==2026.5.1.0`). Added `OpenVinoGenAiPy` (preferred when importable) with `OpenVinoGenAiC` fallback in `scripts/npu_autocomplete_server.py`, and updated `scripts/smartcomplete-npu.service` (`MemoryMax=2000M`) and `scripts/setup-npu-backend.sh`.
- **Continuation prompt tuning:**
  - Raw instruct prompts produced chatty replies; a concise wrapper (`Continue this phrase with the next 1-3 words only (same language, no quotes):\n...`) with chat-template EOS stopping + prefix-echo stripping delivered fast, accurate EN/ES continuations while keeping `/v1/chat/completions` unwrapped via `_raw_generate()`.
- **Measured live Intel NPU 4 metrics (`smartcomplete-npu.service`, `127.0.0.1:11439`):**
  - `/health`: `{"status": "ok", "device": "NPU", "backend": "openvino_genai_py", "model": "llama-3.2-1b-npu-ov", "loaded": true}`
  - **Latency (12 synthetic EN/ES prompts, `max_tokens=10`):** `p50 = 161.7 ms`, `p95 = 297.4 ms` (warm range `89.4–210.5 ms`; cold first call `297.4 ms`).
  - **Memory (`systemd` cgroup):** `MemoryCurrent = 953 MiB` (`999,206,912` bytes), `MemoryPeak = 953 MiB` (`999,235,584` bytes).
  - **Sample synthetic continuations:**
    - `'I will see you '` → `'there'` (`89.4 ms` warm)
    - `'Thank you so much for '` → `'helping you'` (`140.4 ms` warm)
    - `'Looking forward to '` → `'the holiday'` (`113.9 ms` warm)
    - `'Nos vemos '` → `'todos los días'` (`210.5 ms` warm)
    - `'Muchas gracias por '` → `'su tiempo y su experiencia'` (`184.3 ms` warm)
    - `'Buenos días, ¿cómo '` → `'estás?'` (`138.7 ms` warm)
  - **`/v1/chat/completions` smoke test:** `"Reply with one word: pong"` → `"Pong"`.
  - **Cache cleanup:** Removed stale 268 MiB `.blob` left over from Arch's `openvino 2026.4.1`; verified NPU still loads in `1.08s` using only the 17 MiB `2026.5.1.0` cache blob and serves completions cleanly.
  - **CTest verification:** **18/18 passed (100%) in 8.00 sec**.
