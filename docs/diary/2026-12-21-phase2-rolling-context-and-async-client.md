# 2026-12-21 — Phase 2: Rolling Context Buffer and Async Non-Blocking Client

## Context

Continuing from [`2026-12-20-fork-and-baseline.md`](2026-12-20-fork-and-baseline.md), `feat/ux-tweaks` was verified live and ready to merge. The next bottleneck on the Hex-style local LLM roadmap ([`docs/plans/01-hex-style-local-llm-autocomplete.md`](../plans/01-hex-style-local-llm-autocomplete.md)) was Tier 2 integration:
- `Predictor::predict()` and `Predictor::predict_next_word()` invoked `AiReranker::rerank()` synchronously.
- `AiReranker` spawned blocking `fork()/execvp(curl)` subprocesses with temp files and only passed 2 words (`previous_word`, `last_word`) of context.
- Engine bypass checked only `CapabilityFlag::Url`, not `Password` or `Sensitive`.

## What We Decided

- Commit and fast-forward merge `feat/ux-tweaks` (`310e980`) into `main`, then implement Phase 2 on `feat/phase2-async-context`.
- Add a standalone `RollingContextBuffer` (`src/predictor/context_buffer.{h,cpp}`) bounded by UTF-8 codepoint count (default `150`), trimming on codepoint boundaries and avoiding partial leading words when a whitespace boundary exists in the first half of the retained window.
- Replace `fork()/execvp(curl)` and temp files with persistent `libcurl` HTTP/1.1 keep-alive (plus optional `CURLOPT_UNIX_SOCKET_PATH` support for local daemons such as `llama-server`).
- Run Tier 2 requests on a lazily started `AsyncAiReranker` background thread with a single-slot debounced queue (`debounce_ms = 100`), monotonic generation counter, and `CURLOPT_XFERINFOFUNCTION` cancellation so keystrokes and teardown never stall.
- Decouple Tier 1 `Predictor` completely from AI reranking; schedule Tier 2 from `LinuxCompleteEngine`, checking `try_cached_rerank()` first and dispatching UI updates back to the Fcitx5 main loop via `Instance::eventDispatcher().scheduleWithContext(...)`.
- Bump the generation counter on arrow-key navigation so late async replies never reshuffle the visible candidate popup mid-selection.
- Expand field bypass from `Url` to `Url | Password | Sensitive` and reset rolling context on focus changes, `Enter`, cursor jumps, `Ctrl`/`Alt` chords, blocklisted programs, and lifecycle events (`activate`/`deactivate`/`reset`).
- Preserve rolling context across sentence-ending punctuation (`.`, `!`, `?`) while still calling `predictor_->on_sentence_boundary()` so Tier 1 capitalizes the next sentence while Tier 2 retains recent multi-sentence history.

## What We Did

- Committed `feat/ux-tweaks` (`310e980`), fast-forward merged to `main`, and created `feat/phase2-async-context`.
- Added `src/predictor/context_buffer.h` and `src/predictor/context_buffer.cpp`.
- Updated `CMakeLists.txt` to require `CURL` and `Threads`, build `context_buffer.cpp`, link `CURL::libcurl` and `Threads::Threads` publicly on `linuxcomplete_predictor`, and register 3 new CTest suites.
- Refactored `src/predictor/ai_reranker.{h,cpp}`:
  - Appended `debounce_ms`, `unix_socket_path` to `AiRerankerConfig` and `context_text` to `AiRerankRequest` (preserving aggregate-init compatibility).
  - Removed `TempFileGuard`, `exec_curl`, and POSIX subprocess headers.
  - Added `is_local_endpoint()` (allows empty API key and omits `Authorization` header for `127.0.0.1`, `localhost`, `[::1]`, or Unix sockets).
  - Added `CURLOPT_NOPROXY` (`"127.0.0.1,localhost,::1,[::1]"` for TCP, `"*"` for Unix sockets) so local daemon traffic never detours through `http_proxy`.
  - Added `try_cached_rerank()`, `rerank_async_job()`, and `AsyncAiReranker`.
  - Included `context_text` in `build_cache_key()` and in the prompt sent to the model.
- Decoupled `src/predictor/predictor.{h,cpp}` from `AiReranker` and added `previous_word()`, `sentence_start()`, and `config()` getters plus new `PredictorConfig` fields (`ai_debounce_ms`, `ai_unix_socket_path`, `context_buffer_max_chars`).
- Extended `src/engine/engine_config.cpp` (`ai_debounce_ms`, `ai_unix_socket_path`, `context_buffer_max_chars`, and env overrides `LINUXCOMPLETE_AI_DEBOUNCE_MS`, `LINUXCOMPLETE_AI_UNIX_SOCKET`, `LINUXCOMPLETE_AI_API_BASE`) and `config/linuxcomplete.conf`.
- Wired `RollingContextBuffer`, `AsyncAiReranker`, generation tracking, `bypass_protected_field()`, cursor-jump resets, and `schedule_async_rerank()` into `src/engine/engine.{h,cpp}`.
- Added 3 new regression/unit test suites:
  - `tests/context_buffer_test.cpp` (`linuxcomplete_context_buffer`)
  - `tests/async_ai_reranker_test.cpp` (`linuxcomplete_async_ai_reranker`)
  - `tests/engine_phase2_regression.cpp` (`linuxcomplete_engine_phase2_regression`)

## What Worked

- Clean compile with zero new warnings across all library, addon, and test targets.
- HTTP/1.1 keep-alive reused 1 TCP connection across consecutive requests in `linuxcomplete_async_ai_reranker`.
- Unix domain socket transport (`CURLOPT_UNIX_SOCKET_PATH`) worked cleanly against an `AF_UNIX` mock server.
- Debounce coalescing collapsed 5 rapid submissions (`10 ms` apart, `debounce_ms = 60`) into 1 HTTP request for generation 5.
- `AsyncAiReranker::submit()` returned in `< 5 ms` against both a `400 ms`-delayed mock server and an abrupt disconnect.
- Destructor aborted an in-flight `2000 ms` sleeping request promptly via `CURLOPT_XFERINFOFUNCTION` instead of waiting for `timeout_ms = 5000`.
- Full test suite passed **16/16 (100%) in 7.05 sec**.

## What Didn't / Mistakes & Lessons

- **Proxy bypass bug caught immediately by loopback tests:** Initial `libcurl` loopback requests failed with zero hits on the mock server because `http_proxy` routed `http://127.0.0.1:<port>` through the proxy (`400 Bad Request`). Setting `CURLOPT_NOPROXY` fixes both sandboxed tests and real user setups that export `http_proxy`.
- **CMake `set_tests_properties` target vs test name typo:** Line 236 initially passed the executable name (`linuxcomplete_engine_phase2_test`) instead of the test name (`linuxcomplete_engine_phase2_regression`); fixed immediately.
- **Configured Python path mismatch:** The pre-existing `build/CMakeCache.txt` pointed `Python3_EXECUTABLE` to a mise path unavailable inside the sandbox; reconfiguring with `-DPython3_EXECUTABLE=/usr/bin/python3` enabled all 16 CTest suites to run cleanly.
- **Test-only assertion tweaks:** In `context_buffer_test.cpp`, a 20-char tail of `"alpha beta gamma delta epsilon"` landed on whitespace before `"gamma delta epsilon"` (19 chars), not `"delta epsilon"`; in `engine_phase2_regression.cpp`, pressing `Space` after `,` surfaced next-word suggestions so pressing `Escape` before `.` was required to assert raw punctuation append, and `client_b`'s `"ok"` buffer needed clearing with `Escape` before calling `seed(client_b)`.

## Measured Metrics & Verification

- **Git state:** `feat/ux-tweaks` committed as `310e980` and fast-forward merged to `main`; Phase 2 on `feat/phase2-async-context`.
- **Build & Test command:**
  ```bash
  cmake -B build -DCMAKE_INSTALL_PREFIX=/usr -DPython3_EXECUTABLE=/usr/bin/python3
  cmake --build build -j"$(nproc)"
  ctest --test-dir build --output-on-failure
  ```
- **Observed CTest result:** **16/16 passed (100%) in 7.05 sec**:
  - `linuxcomplete_english_grammar_sanity`: `0.06 sec`
  - `linuxcomplete_predictor_learning_regression`: `0.01 sec`
  - `linuxcomplete_predictor_quality_regression`: `0.01 sec`
  - `linuxcomplete_ai_reranker_regression`: `0.00 sec`
  - `linuxcomplete_english_data_regression`: `4.28 sec`
  - `linuxcomplete_data_quality_regression`: `0.01 sec`
  - `linuxcomplete_text_utils`: `0.00 sec`
  - `linuxcomplete_grammar_index`: `0.06 sec`
  - `linuxcomplete_emoji_index`: `0.01 sec`
  - `linuxcomplete_blocklist`: `0.01 sec`
  - `linuxcomplete_rules_validation`: `0.07 sec`
  - `linuxcomplete_rules_tool_regression`: `0.50 sec`
  - `linuxcomplete_engine_shortcuts_regression`: `0.11 sec`
  - `linuxcomplete_context_buffer`: `0.00 sec`
  - `linuxcomplete_async_ai_reranker`: `1.67 sec`
  - `linuxcomplete_engine_phase2_regression`: `0.26 sec`

## Follow-up — Removed `latam` Layout & Added Native XCompose (`Shift+CapsLock`) Support

- **Root cause of recurring Spanish (`latam`) layout:** `~/.config/omarchy/keyboard-layouts` listed `us,latam`, and Omarchy's `indicator.py` switches Hyprland to `latam` on slot 2 without switching back to `us` on slot 3 (`linuxcomplete`). Permanently changed `~/.config/omarchy/keyboard-layouts` to `XKBLAYOUT=us` / `XKBVARIANT=` and ran `hyprctl reload` (verified `l "us"`, `o "omarchy:shift_caps_compose"`, `active keymap: English (US)`).
- **XCompose forwarding gap fixed in `src/engine/engine.{h,cpp}`:** `LinuxCompleteEngine` previously never called `instance_->processComposeString()`, so `Shift+CapsLock` (`Multi_key`) and dead-key sequences failed whenever SmartComplete was active. Added `handle_compose()` (skips modifiers mid-sequence so `Shift+~` works, flushes raw preedit before composing, handles `std::nullopt` / empty / committed strings, resets compose on `Ctrl`/`Alt`/`deactivate`/`reset`, and clears rolling context in password/sensitive/URL fields and blocklisted programs).
- **Verification:** Added `test_xcompose_accents_and_privacy()` to `tests/engine_phase2_regression.cpp` (mid-word accent, `Shift_L` mid-sequence, multi-word macro, invalid sequence recovery, and password/terminal context privacy). Rebuilt cleanly and re-ran `ctest --test-dir build --output-on-failure`: **16/16 passed (100%) in 7.00 sec**.
