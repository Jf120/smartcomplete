# Agent Handoff — SmartComplete Fork (`Jf120/smartcomplete`)

## Project Goal

Evolve this fork of `ekremx25/smartcomplete` into a **Hex Keyboard–style**, system-wide predictive autocomplete engine for Arch Linux / Omarchy (Wayland + Hyprland + Fcitx5):
- **Tier 1 (instant, < 5 ms):** Existing C++ trie, typo map, bigrams, phrases, grammar rules, and fast personal learning.
- **Tier 2 (async, non-blocking, debounced ~80–120 ms):** Rolling ~150-char context buffer calling a persistent local small transformer (`SmolLM2-135M` or `Qwen2.5-0.5B` Q4 via `llama-server` with KV-cache reuse, or OpenVINO on Intel NPU) for next-word / 1–3 word continuations and bilingual **EN/ES** support.

Full architecture and 4-phase roadmap: [`docs/plans/01-hex-style-local-llm-autocomplete.md`](plans/01-hex-style-local-llm-autocomplete.md).
Engineering diary:
- [`docs/diary/2026-12-20-fork-and-baseline.md`](diary/2026-12-20-fork-and-baseline.md)
- [`docs/diary/2026-12-21-phase2-rolling-context-and-async-client.md`](diary/2026-12-21-phase2-rolling-context-and-async-client.md)

## Repo State

- **Local path:** `~/Documents/projects/smartcomplete`
- **Remotes:**
  - `origin` → `https://github.com/Jf120/smartcomplete.git`
  - `upstream` → `https://github.com/ekremx25/smartcomplete.git`
- **`main`:** Includes `feat/ux-tweaks` (`310e980`, fast-forward merged locally; not pushed yet).
- **Current branch:** `feat/phase2-async-context` (Phase 2 complete and committed locally; not pushed yet).
- **Verified status:** `ctest --test-dir build --output-on-failure` → **16/16 passed (100%) in 7.00 sec**.

## What Is Done

### Phase 1 & UX Tweaks (merged into `main` at `310e980`)
- Installed build dependency `nlohmann-json`, enabled `linuxcomplete` in `~/.config/fcitx5/profile`, and configured `~/.config/linuxcomplete/linuxcomplete.conf` with `disabled_programs_extend`: `["ghostty", "antigravity", "antigravity-ide", "nvim", "vim"]`.
- `Tab`-only accept (`Enter` commits raw buffer and passes `Return` through as a newline).
- Removed 11 false-positive / shorthand entries from `data/rules/en_typo_map.txt`.
- Increased personal word/bigram learning weights (`ngram.cpp` `+2` → `+10`, `learn_word` `5` → `25`, `record_user_word` `1` → `5`, completion boost `1` → `3`).

### Phase 2 — Rolling Context & Async Non-Blocking Client (`feat/phase2-async-context`)
1. **UTF-8 rolling context buffer (`src/predictor/context_buffer.{h,cpp}`):**
   - Tracks up to `context_buffer_max_chars` (default `150`) UTF-8 codepoints.
   - Trims on valid codepoint boundaries (safe for Spanish accents `áéíóúñ¿¡`) and drops partial leading words when whitespace exists in the first half of the retained window.
   - Supports `pop_char()`, `replace_suffix()` (for space contraction merges like `i am` → `I'm `), `with_prefix()`, and `clear()`.
2. **Persistent `libcurl` HTTP/1.1 keep-alive & Unix socket client (`src/predictor/ai_reranker.{h,cpp}`):**
   - Removed all `fork()/execvp(curl)` subprocess code and temp files.
   - Added `CURLOPT_TCP_KEEPALIVE`, `CURLOPT_UNIX_SOCKET_PATH`, `CURLOPT_NOPROXY` (`127.0.0.1,localhost,::1,[::1]` or `*` for Unix sockets), and `CURLOPT_XFERINFOFUNCTION` cancellation.
   - Local endpoints (`127.0.0.1`, `localhost`, `[::1]`, or Unix socket) work without an API key and omit the `Authorization` header.
   - Added `AsyncAiReranker` with lazy worker thread, single-slot debounce (`ai_debounce_ms`, default `100`), monotonic generation counter, and prompt/cache inclusion of `context_text`.
3. **Decoupled Tier 1 & engine integration (`src/predictor/predictor.{h,cpp}`, `src/engine/engine.{h,cpp}`, `src/engine/engine_config.cpp`, `config/linuxcomplete.conf`):**
   - Removed synchronous AI calls from `Predictor::predict()` and `Predictor::predict_next_word()`.
   - Added config/env support for `ai_debounce_ms`, `ai_unix_socket_path`, `context_buffer_max_chars`, and `LINUXCOMPLETE_AI_API_BASE`.
   - Expanded `bypass_url_field` → `bypass_protected_field` (`Url | Password | Sensitive`).
   - Resets rolling context on focus change, protected fields, `Enter`, cursor-jump keys, `Ctrl`/`Alt` chords, blocklisted programs, and `activate`/`deactivate`/`reset`; preserves rolling context across `.!?` while still calling `on_sentence_boundary()` for Tier 1 capitalization.
   - Bumps generation on arrow-key navigation so stale async replies never reshuffle the visible popup.
   - Checks `try_cached_rerank()` synchronously, otherwise submits async and refreshes via `Instance::eventDispatcher().scheduleWithContext(...)`.
4. **Tests (`CMakeLists.txt`):**
   - Added `tests/context_buffer_test.cpp` (`linuxcomplete_context_buffer`).
   - Added `tests/async_ai_reranker_test.cpp` (`linuxcomplete_async_ai_reranker`, real loopback HTTP/1.1 keep-alive + `AF_UNIX` mock servers).
   - Added `tests/engine_phase2_regression.cpp` (`linuxcomplete_engine_phase2_regression`).

## Build, Test, and Install Loop (Omarchy-Safe)

```bash
cd ~/Documents/projects/smartcomplete
cmake -B build -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
sudo cmake --install build
systemctl --user restart omarchy-fcitx5.service
```

### Gotchas / Do Not Forget
- **Do NOT run `./install.sh`:** it mutates Hyprland autostart/env config that Omarchy already manages for Fcitx5.
- **Do NOT rely on `PKGBUILD` as-is:** it still points to the legacy `https://github.com/ekremx25/linuxcomplete.git` URL.
- **Stop `omarchy-fcitx5.service` before editing `~/.config/fcitx5/profile`**, otherwise Fcitx5 may overwrite the file on shutdown.
- **Omarchy Fcitx5 toggle key:** `~/.config/fcitx5/config` leaves `Ctrl+Space` unbound and uses a lone `Shift_L` tap (`AltTriggerKeys=Shift_L`) to toggle between `keyboard-us` and `linuxcomplete`.
- **No Qt GUI configtool:** `fcitx5-configtool` opens a folder because the Qt package isn't installed — edit `~/.config/fcitx5/profile` directly.
- **Keyboard layout note:** Removed `latam` from `~/.config/omarchy/keyboard-layouts` (`XKBLAYOUT=us`, `XKBVARIANT=`, keeping `omarchy:shift_caps_compose`). `Shift+CapsLock` (`Multi_key`) and dead-key XCompose sequences are now forwarded natively via `Instance::processComposeString()` in `src/engine/engine.cpp`.
- **ActiveByDefault:** Set `ActiveByDefault=True` in `~/.config/fcitx5/config` so SmartComplete stays active across restarts without needing `Super + I`.
- **Hardcoded Space contractions** (`i am` → `I'm`, `it is` → `it's`, etc.) in `detect_space_autocorrect()` (`src/engine/engine.cpp`) remain active; gate behind a config flag if desired.

## Next Steps (Continue Here)

1. Install `feat/phase2-async-context` live (`sudo cmake --install build && systemctl --user restart omarchy-fcitx5.service`), verify normal typing + protected fields, merge to `main`, and push when ready.
2. Start **Phase 3** from [`docs/plans/01-hex-style-local-llm-autocomplete.md`](plans/01-hex-style-local-llm-autocomplete.md):
   - Set up a local `llama-server` (or OpenVINO/NPU backend) with `SmolLM2-135M` or `Qwen2.5-0.5B` Q4 and KV-cache reuse.
   - Extend Tier 2 from rerank-only to generative 1–3 word continuations, merged with Tier 1 candidates via confidence weighting and deduplication.
   - Benchmark p50/p95 latency, idle RAM, and idle CPU draw on Intel Core Ultra 7 258V (CPU vs Arc 140V vs Intel NPU) and log results in `docs/diary/`.
3. Proceed to **Phase 4** (bilingual EN/ES data + seamless switching).
