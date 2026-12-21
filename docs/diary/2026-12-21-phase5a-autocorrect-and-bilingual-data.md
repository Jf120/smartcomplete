# 2026-12-21 — Phase 5A: Corpus Bilingual Data, QWERTY Autocorrect & Personal Bigram Learning

## Context

After bringing Intel NPU 4 live (`65077f5`), fixing docs/cleanup (`060f035`), and fixing punctuation accepting candidates (`34f3e06`), real typing showed Spanish Tier 1 was too sparse (576 words, 200 bigrams), English predictions felt uneven, and typing typos required manual fixing instead of automatic `Space` autocorrect.

## What We Built

- **Deterministic bilingual data pipeline (`scripts/build_bilingual_data.py`):**
  - Expanded `data/frequency/en_freq.txt` to **25,328** calibrated entries (from FrequencyWords 2018 OpenSubtitles 50k) and upgraded **218** legacy placeholder scores using `max(existing, corpus_score)`.
  - Expanded `data/dict/es_ES.txt` to **25,001** Spanish words, `data/frequency/es_freq.txt` to **25,002** entries, and `data/ngram/es_bigrams.txt` to **501** conversational bigrams.
  - Blocked **2,670** dominant unaccented Spanish misspellings (e.g., `tambien`, `informacion`, `espanol`) from entering `es_ES.txt` while keeping all ambiguous pairs (`esta`, `si`, `mas`, `como`, `que`, `solo`, `tu`, `el`, `mi`, `se`, `de`, `te`).
  - Added missing `misspell`, `misspelled`, and `misspelling` entries to `data/dict/en_US.txt` / `en_freq.txt`.
- **QWERTY-weighted `AutoCorrector` (`src/predictor/autocorrect.{h,cpp}`):**
  - Length-bucketed index of top **45,000** high-frequency words (`freq >= 60`) plus **3,928** unambiguous Spanish accent restorations.
  - Weighted Damerau-Levenshtein costs: diacritic base match `0.15`, doubled-letter insert/delete `0.55`, adjacent QWERTY substitution `0.65`, adjacent transposition `0.75`, general edit `1.0`.
  - Strict safety gate skips `< 3` codepoints, ALL-CAPS acronyms (`API`, `NPU`), `mixedCase`, digits/symbols, valid EN/ES/user words, and `never_autocorrect_` entries.
- **Engine integration (`src/engine/engine.{h,cpp}`, `engine_config.cpp`, `config/linuxcomplete.conf`):**
  - Added `"auto_correct_enabled"` (default `true`, env override `LINUXCOMPLETE_AUTO_CORRECT`).
  - Wired `PendingAutocorrectUndo`: immediate `Backspace` after an autocorrected `Space` reverts to the exact original text via `SurroundingText`, adds it to `~/.local/share/linuxcomplete/user/never_autocorrect.txt`, learns it as a valid user word, and saves immediately.
  - Skipped dictionary autocorrect learning/persistence in `Sensitive` fields.
- **Personal learning upgrades (`src/predictor/predictor.{h,cpp}`):**
  - Raised `user_ngram_` weight from `6` → `500` (`previous_word_` `4` → `120`) so personal EN/ES/Spanglish bigrams beat generic defaults after 3 uses.
  - Added periodic autosave every 25 completed words and common Spanish sentence starters.
- **Regression suite (`tests/autocorrect_test.cpp`):**
  - Covers EN typos, ES typos & unambiguous auto-accents, ambiguous word protection, acronym/code safety, same-length popup visibility, `Space` autocorrect + immediate `Backspace` undo + persistence across restart, and personal bigram learning.

## Bugs & Bottlenecks Caught Proactively

1. **Legacy `en_freq.txt` placeholder scores:** Everyday words were stuck at tiny numbers (`hello 250`, `tomorrow 160`, `open 24`, `always 42`) while newly imported corpus words scaled up to `4500`, causing `helo` to lose to `hell` (`3181`) and weakening English completions. Upgrading legacy entries via `max(existing, corpus_score)` fixed this at the root.
2. **Stray `manana` in `es_ES.txt` / `es_freq.txt`:** `en_US.txt` contains `manana` (`freq=1`) as a loanword, which let OpenSubtitles `manana` (`218`) slip into `es_ES.txt` against `mañana` (`14,200`). Removed it from Spanish data and added a rare-loanword override (`valid_freq <= 5 && accented_freq >= 1000`) in `AutoCorrector::finalize()`.
3. **Upstream `filter_candidates()` & `update_candidates()` dropped typo corrections:** Non-prefix and same-length corrections (`teh`→`the`, `recieve`→`receive`) were filtered out before reaching the popup. Adding `Candidate::is_correction` fixed both paths.
4. **`text_utils::match_case_to_buffer()` never uppercased:** Fixed leading uppercase preservation so `Teh`→`The` and `Manana`→`Mañana`.
5. **Doubled-letter cost vs QWERTY vertical adjacency:** `o` and `l` are adjacent vertically on QWERTY (`0.65`), so `helo`→`hell` initially beat `helo`→`hello` (`0.70`). Lowering doubled-letter insert/delete cost to `0.55` fixed it naturally without special-casing.
6. **`user_ngram_` weight mismatch:** System bigrams scored `~940 * 12 = 11,280`, while 3 uses of a personal bigram scored only `30 * 24 = 720`. Raising `user_ngram_` weight to `500` makes 3 repetitions (`15,000`) reliably win.

## Verification

- `cmake --build build -j"$(nproc)"`: clean compile, **zero warnings**.
- `ctest --test-dir build --output-on-failure`: **19/19 passed (100%) in 22.51 sec**.
- Loaded dataset stats: **`94,607` words**, **`45,000` autocorrect words** (**`3,928` unambiguous accents**), **`5,394` bigram heads**, **`296` phrase triggers**, **`303` emojis**.
