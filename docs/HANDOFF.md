# Agent Handoff — SmartComplete Fork (`Jf120/smartcomplete`)

## Project Goal

Evolve this fork of `ekremx25/smartcomplete` into a **Hex Keyboard–style**, system-wide predictive autocomplete engine for Arch Linux / Omarchy (Wayland + Hyprland + Fcitx5):
- **Tier 1 (instant, < 5 ms):** Existing C++ trie, typo map, bigrams, phrases, grammar rules, and fast personal learning.
- **Tier 2 (async, non-blocking, debounced ~80–120 ms):** Rolling ~150-char context buffer calling a persistent local small transformer (`SmolLM2-135M` or `Qwen2.5-0.5B` Q4 via `llama-server` with KV-cache reuse, or OpenVINO on Intel NPU) for next-word / 1–3 word continuations and bilingual **EN/ES** support.

Full architecture and 4-phase roadmap: [`docs/plans/01-hex-style-local-llm-autocomplete.md`](plans/01-hex-style-local-llm-autocomplete.md).
Dated engineering log: [`docs/diary/2026-12-20-fork-and-baseline.md`](diary/2026-12-20-fork-and-baseline.md).

## Repo State

- **Local path:** `~/Documents/projects/smartcomplete`
- **Remotes:**
  - `origin` → `https://github.com/Jf120/smartcomplete.git`
  - `upstream` → `https://github.com/ekremx25/smartcomplete.git`
- **Current branch:** `feat/ux-tweaks` (branched from `main`; **working tree has uncommitted changes** ready to install/test live and commit).
- **Verified status:** `cmake --build build -j"$(nproc)" && ctest --test-dir build --output-on-failure` → **13/13 passed (100%) in 4.06 sec**.

## What Is Done

### Environment & Omarchy Integration
- Installed build dependency `nlohmann-json`.
- Built and installed baseline to `/usr` (re-install needed after `feat/ux-tweaks` build — see below).
- Enabled `linuxcomplete` in `~/.config/fcitx5/profile` (`DefaultIM=linuxcomplete`, `Groups/0/Items/1=linuxcomplete`).
- Pre-configured `~/.config/linuxcomplete/linuxcomplete.conf` with `disabled_programs_extend`: `["ghostty", "antigravity", "antigravity-ide", "nvim", "vim"]`.

### Changes on `feat/ux-tweaks` (uncommitted)
1. **`Tab`-only accept (`Enter` always inserts a newline):**
   - `src/engine/engine.cpp` (~lines 216–239): split `Tab` and `Enter` so `Enter` commits raw buffer, clears candidates, and passes `Return` through unconsumed.
   - `tests/engine_shortcuts_regression.cpp` (~lines 155–208, ~289–292): updated `compact_list()` and mode `1` of `committed_text_replaces_preedit()` to verify `Tab`-only accept and `Return` pass-through.
2. **Cleaned false-positive typo rules:**
   - `data/rules/en_typo_map.txt`: removed 11 valid-word / aggressive shorthand entries (`advise`, `bc`, `mount`, `msg`, `pic`, `prob`, `ques`, `rn`, `tho`, `ur`, `yr`). Kept genuine typos and contractions.
3. **Faster personal learning:**
   - `src/predictor/ngram.cpp` (line 94): bigram step `+2` → `+10`.
   - `src/predictor/predictor.cpp` (~lines 536–541, ~657–659): `learn_word` trie insert `5` → `25`, `record_user_word` `1` → `5`, completion boost `1` → `3`.
   - `tests/predictor_learning_regression.cpp` (~lines 96–101): updated expected bigram counts `2` → `10`.

## Build, Test, and Install Loop (Omarchy-Safe)

```bash
cd ~/Documents/projects/smartcomplete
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
- **Keyboard layout note:** `linuxcomplete` does **not** alter XKB layouts (`Allow Overriding System XKB Settings=False` in `wayland.conf`). If typing outputs Spanish punctuation, check Hyprland's active layout with `hyprctl getoption input:kb_layout` and reset with `hyprctl switchxkblayout all 0`.

## Known Remaining UX Item

- Hardcoded Space contractions (`i am` → `I'm`, `you are` → `you're`, `we are` → `we're`, `they are` → `they're`, `it is` → `it's`, `dont` → `don't`) live in `detect_space_autocorrect()` in `src/engine/engine.cpp` (~lines 471–496). Still active; gate behind a config flag (e.g., `space_contractions_enabled`) or remove if the user asks.

## Next Steps (Continue Here)

1. Confirm the user installed `feat/ux-tweaks` (`sudo cmake --install build && systemctl --user restart omarchy-fcitx5.service`), test it live, and commit the branch once happy.
2. Start **Phase 2** from [`docs/plans/01-hex-style-local-llm-autocomplete.md`](plans/01-hex-style-local-llm-autocomplete.md):
   - Add a rolling ~150-char context buffer in `src/engine/engine.*` (reset on focus change, password fields, cursor jumps).
   - Replace blocking `fork()/execvp(curl)` in `src/predictor/ai_reranker.*` with an async worker thread, debounce (~80–120 ms), persistent local HTTP/Unix-socket client, and generation counter so keystrokes never stall.
3. Proceed to **Phase 3** (generative 1–3 word continuations with `SmolLM2-135M` or `Qwen2.5-0.5B` via `llama-server` / OpenVINO on Lunar Lake CPU/Arc/NPU) and **Phase 4** (bilingual EN/ES).
4. Record benchmarks and lessons in a new dated file under `docs/diary/`.
