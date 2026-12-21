# 2026-12-20 — Fork Setup, Omarchy Baseline, and Initial UX Tweaks

## Context

Goal: evaluate `ekremx25/smartcomplete` as a foundation for a Hex Keyboard–style, system-wide predictive autocomplete engine on Arch Linux / Omarchy (Wayland + Hyprland + Fcitx5), targeting instant mid-word completion plus low-latency local small-transformer next-word prediction (English and Spanish).

Baseline environment:
- OS/WM: Omarchy 4.6.1-1 (Arch Linux, Wayland, Hyprland 0.57.2)
- IME already running: `fcitx5 5.1.24-1`, `fcitx5-gtk 5.1.8-1`, `fcitx5-qt 5.1.17-1` via `omarchy-fcitx5.service`
- Build tools: `cmake 4.5.1-1`, `gcc 16.2.1`, `nlohmann-json` (installed during setup)
- Hardware class: x86_64 hybrid laptop (30 GiB RAM, Intel Arc integrated GPU + Intel NPU `intel_vpu`)

## What We Decided

- Fork `ekremx25/smartcomplete` (`Jf120/smartcomplete`) instead of starting from scratch or switching to IBus.
- Skip upstream `./install.sh` because it modifies Hyprland autostart/environment configuration that Omarchy already manages for Fcitx5.
- Build and install directly from the local fork with CMake (`cmake -B build -DCMAKE_INSTALL_PREFIX=/usr`), bypassing `PKGBUILD` because it still points to the legacy `linuxcomplete.git` repository URL.
- Follow a 4-phase roadmap documented in [`docs/plans/01-hex-style-local-llm-autocomplete.md`](../plans/01-hex-style-local-llm-autocomplete.md).
- On branch `feat/ux-tweaks`, land three immediate usability fixes before Phase 2:
  1. Make `Tab` the sole candidate accept key (`Enter` commits raw buffer and passes through as a newline).
  2. Remove 11 valid-word / aggressive shorthand entries from `data/rules/en_typo_map.txt`.
  3. Increase personal word and bigram learning weights so adaptation happens quickly.

## What We Did

- Forked and cloned `ekremx25/smartcomplete` into `smartcomplete/` (`origin` → `Jf120/smartcomplete`, `upstream` → `ekremx25/smartcomplete`).
- Verified `CMakeLists.txt` build targets, install dirs, and test suite layout (13 CTest suites).
- Installed baseline build to `/usr`, added `linuxcomplete` to `~/.config/fcitx5/profile` (`DefaultIM=linuxcomplete`, `Items/1=linuxcomplete`), and pre-configured `~/.config/linuxcomplete/linuxcomplete.conf` with `disabled_programs_extend` for `ghostty`, `antigravity`, `antigravity-ide`, `nvim`, and `vim`.
- Created branch `feat/ux-tweaks` from `main` and applied:
  - `src/engine/engine.cpp`: split `Tab` and `Enter` so `Enter` commits raw buffer and lets the app insert a newline.
  - `data/rules/en_typo_map.txt`: removed `advise`, `bc`, `mount`, `msg`, `pic`, `prob`, `ques`, `rn`, `tho`, `ur`, `yr`.
  - `src/predictor/ngram.cpp`: bigram learning step `+2` → `+10`.
  - `src/predictor/predictor.cpp`: `learn_word` trie insert `5` → `25`, `record_user_word` `1` → `5`, completion boost `1` → `3`.
  - `tests/engine_shortcuts_regression.cpp`: updated `compact_list()` and mode `1` of `committed_text_replaces_preedit()` for `Tab`-only accept and `Return` pass-through.
  - `tests/predictor_learning_regression.cpp`: updated expected bigram counts from `2` to `10`.
- Added `docs/HANDOFF.md`, `docs/plans/01-hex-style-local-llm-autocomplete.md`, and `docs/diary/README.md`.

## What Worked

- Clean `gh repo fork` setup with both `origin` and `upstream` remotes configured.
- `smartcomplete` cleanly separates Fcitx5 engine code (`src/engine/`) from the predictor library (`src/predictor/`).
- Activating `linuxcomplete` directly in `~/.config/fcitx5/profile` (with `omarchy-fcitx5.service` stopped first) loaded cleanly with 74,164 words, 42,407 bigrams, 732 phrases, and 25,296 grammar/triple rules.
- Full test suite passed 13/13 after updating `engine_shortcuts_regression.cpp` mode `1`.

## What Didn't / Mistakes & Lessons

- `fcitx5-configtool` on Omarchy is a wrapper without the Qt GUI installed; editing `~/.config/fcitx5/profile` with `omarchy-fcitx5.service` stopped is the reliable path.
- Omarchy's `~/.config/fcitx5/config` leaves `Ctrl+Space` unbound and uses a lone `Shift_L` tap (`AltTriggerKeys`) to toggle Fcitx5 IMs.
- Initial `linuxcomplete` layout confusion was caused by Hyprland's active XKB layout index being `1` (`latam`), not by `linuxcomplete` itself (`Allow Overriding System XKB Settings=False` in `wayland.conf`).
- Upstream `PKGBUILD` still references `https://github.com/ekremx25/linuxcomplete.git`.
- Upstream `tests/engine_shortcuts_regression.cpp` had a second `Return`-accept assertion in `committed_text_replaces_preedit()` (mode `1`) that caught the behavior change cleanly.
- Upstream `AiReranker` is synchronous (`fork()/execvp(curl)`), rerank-only, and limited to 2-word context — Phase 2 and Phase 3 address those gaps.
- Hardcoded Space contractions (`i am` → `I'm`, `it is` → `it's`, etc.) in `src/engine/engine.cpp` (`detect_space_autocorrect`) are still enabled; make them configurable if they get in the way.

## Measured Metrics & Verification

- Remotes verified via `git remote -v`: `origin` (`Jf120/smartcomplete.git`), `upstream` (`ekremx25/smartcomplete.git`).
- Fcitx5 load log: `74164` words, `13051` grammar rules, `12245` triple rules, `275` typo rules (baseline before `-11` removal), `235` phrase bonus, `128` context bonus, `42407` bigrams, `732` phrases; `Loaded addon linuxcomplete`.
- `cmake --build build -j"$(nproc)" && ctest --test-dir build --output-on-failure` on `feat/ux-tweaks`: **13/13 passed (100%) in 4.06 sec**.
  - Note: `linuxcomplete_english_data_regression` took `3.57 sec`; all other 12 suites completed in `≤ 0.31 sec` each.
