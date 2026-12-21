# Agent Handoff — SmartComplete Fork (`Jf120/smartcomplete`)

## Project Goal

Evolve this fork of `ekremx25/smartcomplete` into a **Hex Keyboard–style**, system-wide predictive autocomplete engine for Arch Linux / Omarchy (Wayland + Hyprland + Fcitx5):
- **Tier 1 (instant, < 5 ms):** Bilingual EN/ES C++ trie (accent-insensitive matching on a US keyboard), typo map, bigrams, phrases, grammar rules, and fast personal learning.
- **Tier 2 (async, non-blocking, debounced ~90–100 ms):** Rolling ~150-char UTF-8 context buffer calling a battery-friendly local Intel NPU OpenVINO GenAI server (`OpenVINO/Qwen2-0.5B-Instruct-int4-ov`, ~380 MB INT4) on `127.0.0.1:11439` for 1–3 word continuations (and reusable by other local agents/tools via OpenAI-compatible HTTP).

Full architecture and roadmap: [`docs/plans/01-hex-style-local-llm-autocomplete.md`](plans/01-hex-style-local-llm-autocomplete.md).
Engineering diary:
- [`docs/diary/2026-12-20-fork-and-baseline.md`](diary/2026-12-20-fork-and-baseline.md)
- [`docs/diary/2026-12-21-phase2-rolling-context-and-async-client.md`](diary/2026-12-21-phase2-rolling-context-and-async-client.md)
- [`docs/diary/2026-12-21-phase3-4-npu-generative-and-bilingual.md`](diary/2026-12-21-phase3-4-npu-generative-and-bilingual.md)

## Repo State

- **Local path:** `~/Documents/projects/smartcomplete`
- **Remotes:**
  - `origin` → `https://github.com/Jf120/smartcomplete.git`
  - `upstream` → `https://github.com/ekremx25/smartcomplete.git`
- **`main`:** Includes `feat/ux-tweaks` (`310e980`, fast-forward merged locally; not pushed yet).
- **`feat/phase2-async-context`:** Ends at `9ec8889` (Phase 2 + XCompose forwarding; not pushed yet).
- **Current branch:** `feat/phase3-4-npu-bilingual` (bug fixes + Phase 3 generative Tier 2 + Intel NPU server scripts + Phase 4 bilingual EN/ES Tier 1; not pushed yet).
- **Verified status:** `ctest --test-dir build --output-on-failure` → **18/18 passed (100%) in 7.96 sec**.

## What Is Done

### Live System Configuration
- `~/.config/omarchy/keyboard-layouts`: `XKBLAYOUT=us` / `XKBVARIANT=` (`latam` permanently removed).
- `~/.config/fcitx5/config`: `ActiveByDefault=True`, empty `[Hotkey/AltTriggerKeys]` (no accidental `Shift_L` toggle).
- `~/.XCompose`: `<Multi_key> <space> <n> : "Jorge Flores Hammond"`.
- `~/.config/linuxcomplete/linuxcomplete.conf`: `disabled_programs_extend` includes `ghostty`, `antigravity`, `antigravity-ide`, `nvim`, `vim`.

### Bug Fixes + Phase 3 + Phase 4 (`feat/phase3-4-npu-bilingual`)
1. **3 live bugs fixed:**
   - `CapabilityFlag::Sensitive` now keeps Tier 1 offline predictions visible (only `Url | Password` fully bypass), while never learning words, retaining context, or calling Tier 2 AI.
   - `Super` shortcuts now flush & pass through alongside `Ctrl`/`Alt`.
   - Blocklist prefix matching now requires pattern length `>= 4` (so `"st"` doesn't block `"steam"`/`"studio"`).
   - Added `LINUXCOMPLETE_DEBUG=1` once-per-IC bypass logging.
2. **Phase 3 — Generative Tier 2 + Intel NPU OpenVINO server:**
   - `AiReranker` / `AsyncAiReranker` support `ai_mode: "generate"` and `ai_max_words: 3` via `/v1/completions` (progressive 1–3 word continuations, cached & deduplicated ahead of Tier 1, even with 0 Tier 1 hits).
   - Added `scripts/npu_autocomplete_server.py` (OpenAI-compatible `/health`, `/v1/models`, `/v1/completions`, `/v1/chat/completions` on `127.0.0.1:11439`, NPU-first with CPU fallback, `--idle-unload-seconds`, 0% idle polling, `--mock` mode), `scripts/smartcomplete-npu.service`, and `scripts/setup-npu-backend.sh`.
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

To enable the battery-friendly Intel NPU local model (downloads ~380 MB INT4 `OpenVINO/Qwen2-0.5B-Instruct-int4-ov` and benchmarks real p50/p95 latency):
```bash
~/Documents/projects/smartcomplete/scripts/setup-npu-backend.sh
```

### Gotchas / Do Not Forget
- **Do NOT run `./install.sh`:** it mutates Hyprland autostart/env config that Omarchy already manages for Fcitx5.
- **Test popup outside blocklisted apps:** `antigravity`, `ghostty`, `nvim`, and `vim` are intentionally blocklisted in `~/.config/linuxcomplete/linuxcomplete.conf` — test predictions in Firefox, Omamail, or a plain text field.
- **Stop `omarchy-fcitx5.service` before editing `~/.config/fcitx5/profile` or `~/.config/fcitx5/config`**, or use `/usr/share/omarchy/bin/omarchy-restart-xcompose`.
- **Debug bypasses live:** launch Fcitx5 with `LINUXCOMPLETE_DEBUG=1` to see which `ic->program()` or capability flag triggered bypass.

## Next Steps (Continue Here)

1. Run `sudo cmake --install build && systemctl --user restart omarchy-fcitx5.service` and test live in Firefox/Omamail (EN + ES accent-insensitive completion + `Shift+CapsLock` accents + `<Multi_key> <space> <n>`).
2. Run `./scripts/setup-npu-backend.sh` to install OpenVINO GenAI + Intel NPU driver, benchmark real Lunar Lake NPU p50/p95 latency & idle RAM/power, and record measurements in `docs/diary/`.
3. Enable generative mode in `~/.config/linuxcomplete/linuxcomplete.conf` (`ai_rerank_enabled: true`, `ai_mode: "generate"`, `ai_api_base: "http://127.0.0.1:11439/v1"`), test live, merge branches to `main`, and push when ready.
