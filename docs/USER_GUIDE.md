# SmartComplete User Guide

SmartComplete is a fast, private, system-wide predictive autocomplete engine for Linux (Wayland / X11 via Fcitx5). It combines:
- **Instant offline bilingual predictions** (English & Spanish on a single US keyboard — type `manana` and get `mañana`, across ~94.6K combined words).
- **Automatic `Space` autocorrect with instant `Backspace` undo** (fixes typos like `teh `→`the `, `mispelling `→`misspelling `, `porqeu `→`porque `, and unambiguous missing accents like `tambien `→`también `).
- **Optional local AI continuations** (1–3 word Hex-style suggestions powered by an **Intel NPU**, or any OpenAI-compatible endpoint).
- **Native accent & macro support** via `Shift+CapsLock` (`XCompose`).
- **Strong privacy defaults** — passwords, URLs, and sensitive fields never hit any AI backend, and the local NPU server stays strictly on `127.0.0.1`.

---

## Requirements

| Feature | Requirement |
|---|---|
| **Core (Tier 1 offline EN/ES)** | Linux with Fcitx5, CMake, C++17 compiler, `libcurl`, `nlohmann-json`, Python 3 (for tests). |
| **Optional Intel NPU (Tier 2 AI)** | Intel Core Ultra processor with NPU (e.g., Lunar Lake / Intel NPU 4), `/dev/accel/accel0`, `intel-npu-driver`, `intel-npu-compiler`, `uv`, ~1 GB disk (~700 MB model + venv), ~953 MiB RAM when loaded. |
| **Alternative Tier 2 AI** | Any local or remote OpenAI-compatible API server (Ollama, vLLM, OpenAI, Unix socket server). |

---

## Installation (Arch / Omarchy)

> **Omarchy note:** Do **not** run `./install.sh` — it modifies Hyprland and Fcitx5 configs that Omarchy manages. Use the CMake install loop below instead.

### 1. Build, test, and install the Fcitx5 addon

```bash
cd ~/Documents/projects/smartcomplete
cmake -B build -DCMAKE_INSTALL_PREFIX=/usr -DPython3_EXECUTABLE=/usr/bin/python3
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
sudo cmake --install build
systemctl --user restart omarchy-fcitx5.service
```

### 2. Optional: Set up the battery-friendly Intel NPU server

```bash
~/Documents/projects/smartcomplete/scripts/setup-npu-backend.sh
```

This script:
1. Installs `intel-npu-driver`, `intel-npu-compiler`, and `uv`, and grants your user `rw` access to `/dev/accel/accel0` (`render` group + ACL).
2. Creates an isolated Python 3.12 venv (`~/.local/share/smartcomplete/venv`) with Intel's AVX2-enabled `openvino-genai` wheel.
3. Exports `unsloth/Llama-3.2-1B` (base, ~744 MB symmetric channel-wise INT4) to `~/.local/share/smartcomplete/models/llama-3.2-1b-base-npu-ov` using a temporary CPU-only `optimum-intel` venv (`torch==2.8.0+cpu`).
4. Installs and enables `smartcomplete-npu.service` (`systemd --user`) on `http://127.0.0.1:11439`.
5. Runs a health check and a 12-prompt EN/ES latency benchmark.

---

## Everyday Usage

### Keyboard Shortcuts

| Key | Action |
|---|---|
| `Tab` | Accept the highlighted (or first) suggestion |
| `↑` / `↓` | Move between suggestions |
| `Space` | Commit the current word, apply safe autocorrect/auto-accent, and trigger next-word predictions |
| `Backspace` *(immediately after autocorrect)* | Undo the autocorrection and permanently add that word to your `never_autocorrect.txt` list |
| `Enter` | Insert a newline / submit (never accidentally accepts a suggestion) |
| `Esc` | Commit your exact typed word as-is, dismiss suggestions, and prevent autocorrecting it |
| `Ctrl+Space` | Toggle SmartComplete on/off |
| `Shift+CapsLock` | Compose key (`Multi_key`) for accents and `~/.XCompose` macros |

### Automatic Autocorrect & Undo

When `"auto_correct_enabled": true` (default), pressing `Space` automatically fixes clear typos and unambiguous missing Spanish accents in `< 2 ms`:
- **English:** `teh ` → `the `, `recieve ` → `receive `, `tomorow ` → `tomorrow `, `helo ` → `hello `, `mispelling ` → `misspelling `
- **Spanish:** `tambien ` → `también `, `manana ` → `mañana `, `informacion ` → `información `, `espanol ` → `español `, `porqeu ` → `porque `, `gracais ` → `gracias `
- **What it never touches:** ALL-CAPS acronyms (`API`, `NPU`), `camelCase`, words with digits/symbols, valid EN/ES/learned words, and ambiguous Spanish words (`esta`, `si`, `mas`, `como`, `que`, `solo`, `tu`, `el`, `mi`, `se`, `de`, `te`).
- **Undo in one keystroke:** If an autocorrection ever guesses wrong, press `Backspace` immediately after `Space`. In apps with `SurroundingText`, SmartComplete restores what you literally typed; even in apps without `SurroundingText` (some Electron/browser fields), `Backspace` still permanently adds the word to `~/.local/share/linuxcomplete/user/never_autocorrect.txt` so it won't fight you again. You can also press `Esc` mid-word to keep your exact typed word and block autocorrecting it.

### Bilingual Typing (No Layout Switching Needed)

Keep your keyboard on **US (`us`)** and type naturally in English or Spanish:

| You type | SmartComplete suggests |
|---|---|
| `manan` / `manana` | `mañana` |
| `tambie` | `también` |
| `informac` | `información` |
| `espan` | `Español` |
| `buenos ` | `días` |
| `muchas ` | `gracias` |
| `nos vemos ` | `mañana` (Tier 1) / `todos los días` (Tier 2 NPU) |
| `I will see you ` | `there` (Tier 2 NPU) |
| `Looking forward to ` | `the holiday` (Tier 2 NPU) |

### Typing Accents & Custom Macros (`Shift+CapsLock`)

Press `Shift+CapsLock` (release both), then type the sequence:
- Accents: `'` then `a`/`e`/`i`/`o`/`u` → `á`/`é`/`í`/`ó`/`ú`; `~` then `n` → `ñ`; `"` then `u` → `ü`.
- Custom text macros live in `~/.XCompose`, for example:
  ```text
  <Multi_key> <space> <n> : "Your Full Name"
  ```
  After editing `~/.XCompose`, reload with `/usr/share/omarchy/bin/omarchy-restart-xcompose`.

### Emoji Shortcodes

Type `:` followed by a keyword (e.g., `:smile` → 😊, `:heart` → ❤️).

---

## Configuration Reference

Edit `~/.config/linuxcomplete/linuxcomplete.conf`, then restart Fcitx5 (`systemctl --user restart omarchy-fcitx5.service`).

### Recommended Config (Bilingual EN/ES + Local Intel NPU)

```json
{
    "max_candidates": 5,
    "min_prefix_length": 2,
    "learn_new_words": true,
    "auto_correct_enabled": true,
    "collect_training_data": false,

    "languages": ["en", "es"],

    "ai_rerank_enabled": true,
    "ai_mode": "generate",
    "ai_max_words": 3,
    "ai_model": "llama-3.2-1b-base-npu-ov",
    "ai_api_base": "http://127.0.0.1:11439/v1",
    "ai_debounce_ms": 90,
    "ai_timeout_ms": 800,
    "ai_smart_fallback": true,
    "ai_max_cache_entries": 128,
    "context_buffer_max_chars": 150,

    "disabled_programs_extend": ["ghostty", "antigravity", "antigravity-ide", "nvim", "vim"]
}
```

### All Options

| Key | Default | Description |
|---|---|---|
| `max_candidates` | `5` | Maximum suggestions shown in the popup. |
| `min_prefix_length` | `2` | Minimum characters before prefix completions appear. |
| `learn_new_words` | `true` | Learn and boost words/bigrams you accept or type (autosaves every 25 words). |
| `auto_correct_enabled` | `true` | Enables automatic `Space` typo & unambiguous accent correction (override with `LINUXCOMPLETE_AUTO_CORRECT=0/1`). |
| `collect_training_data` | `false` | Opt-in local PII-scrubbed sentence collector (`0700`/`0600` JSONL) for optional Phase 5C LoRA personalization (override with `LINUXCOMPLETE_COLLECT_TRAINING_DATA=0/1`). |
| `training_corpus_path` | *(default under `~/.local/share/smartcomplete/training/corpus.jsonl`)* | Optional override path for the local training corpus JSONL. |
| `languages` | `["en", "es"]` | Active Tier 1 dictionaries loaded together. |
| `disabled_programs` | *(27 terminals/shells)* | **Replaces** the default blocklist if specified. |
| `disabled_programs_extend` | `[]` | **Appends** app names to the default blocklist (recommended). Prefix matching only applies to names `>= 4` chars so `"st"` won't block `"steam"` or `"studio"`. |
| `ai_rerank_enabled` | `false` | Enables async Tier 2 AI calls. |
| `ai_mode` | `"rerank"` | `"rerank"` reorders Tier 1 hits; `"generate"` predicts 1–3 word continuations via `/v1/completions`. |
| `ai_max_words` | `3` | Maximum progressive words generated in `"generate"` mode. |
| `ai_model` | `"gpt-4o-mini"` | Model name sent in API requests (`"llama-3.2-1b-base-npu-ov"` for the local NPU server). |
| `ai_api_base` | *(OpenAI default)* | Base URL (`"http://127.0.0.1:11439/v1"` for local NPU). |
| `ai_unix_socket_path` | `""` | Optional Unix domain socket path for zero-TCP IPC. |
| `ai_api_key_env` / `ai_api_key_file` | `""` | Env var name or file path holding a Bearer token (not needed for local NPU). |
| `ai_debounce_ms` | `100` | Wait time after the last keystroke before sending a Tier 2 request. |
| `ai_timeout_ms` | `1200` | Request timeout in milliseconds. |
| `ai_smart_fallback` | `true` | Allows Tier 2 to trigger when Tier 1 confidence is low or empty. |
| `ai_uncertainty_gap_threshold` | `160` | Score gap threshold controlling smart fallback. |
| `ai_max_cache_entries` | `128` | Max cached Tier 2 responses (LRU). |
| `context_buffer_max_chars` | `150` | Max UTF-8 characters retained in the rolling context window. |
| `ai_debug_logging` | `false` | Logs Tier 2 timing/debug info. |

> **Environment variable overrides:** Most `ai_*` options can also be overridden with `LINUXCOMPLETE_AI_*` environment variables (e.g., `LINUXCOMPLETE_AI_ENABLED=1`, `LINUXCOMPLETE_AI_MODE=generate`, `LINUXCOMPLETE_AI_API_BASE=...`).

---

## Reusing the Local NPU Server with Other Tools & Agents

Because `smartcomplete-npu.service` speaks standard OpenAI HTTP on `127.0.0.1:11439`, any local script, editor plugin, or AI agent can share the same lightweight NPU model without loading another copy into RAM.

### Health check
```bash
curl --noproxy 127.0.0.1 -sf http://127.0.0.1:11439/health
```
```json
{"status": "ok", "device": "NPU", "backend": "openvino_genai_py", "model": "llama-3.2-1b-base-npu-ov", "loaded": true, "min_confidence": 0.16, "language_filter": true, "prompt_mode": "raw", "max_completion_tokens": 4}
```

### Text completion (`/v1/completions`)
```bash
curl --noproxy 127.0.0.1 -sf http://127.0.0.1:11439/v1/completions \
  -H "Content-Type: application/json" \
  -d '{"prompt": "Looking forward to ", "max_tokens": 10, "temperature": 0.0, "stop": ["\n", "."]}'
```

### Chat completion (`/v1/chat/completions`)
```bash
curl --noproxy 127.0.0.1 -sf http://127.0.0.1:11439/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{"messages": [{"role": "user", "content": "Summarize in one sentence: local NPUs save battery."}], "max_tokens": 40}'
```

### Managing Power & Memory
The default unit (`~/.config/systemd/user/smartcomplete-npu.service`) uses `--idle-unload-seconds 600` (unloads after 10 minutes idle, reloads in ~1.08 s from cache), `Nice=5`, `CPUQuota=100%`, and `MemoryMax=2000M`. Edit the unit and run:
```bash
systemctl --user daemon-reload && systemctl --user restart smartcomplete-npu.service
```

---

## Privacy Guarantees

- **Password & URL fields:** SmartComplete completely bypasses these inputs — no popup, no buffer, no learning, no AI.
- **Sensitive fields (`autocomplete="off"`):** Offline Tier 1 suggestions still work, but words are **never** learned, stored in the rolling context buffer, or sent to Tier 2 AI.
- **Local-only AI:** The NPU server binds exclusively to `127.0.0.1:11439` and makes zero outbound calls after model download.
- **Opt-in training corpus:** `collect_training_data` defaults to `false`; when enabled, every sentence is PII-scrubbed and saved strictly locally (`0700` dir / `0600` JSONL).

---

## Personalizing Your NPU Model (Phase 5C LoRA)

Once you have opted in (`"collect_training_data": true` in `~/.config/linuxcomplete/linuxcomplete.conf`), SmartComplete quietly collects clean, PII-scrubbed EN/ES sentences locally at `~/.local/share/smartcomplete/training/corpus.jsonl`.

### 1. Check corpus readiness (no PyTorch needed)
```bash
/usr/bin/python3 ~/Documents/projects/smartcomplete/scripts/train_lora.py --dry-run
```
You can also include local plain-text or Markdown files with `--import-text ~/path/to/notes.txt`.

### 2. Train, merge, and export to Intel NPU 4
```bash
~/Documents/projects/smartcomplete/scripts/export_lora_npu.sh
```
This exports a separate symmetric INT4 model to `~/.local/share/smartcomplete/models/llama-3.2-1b-personal-npu-ov` (keeping `llama-3.2-1b-base-npu-ov` intact for instant rollback) and prints exact commands to A/B benchmark via `scripts/eval_npu_completions.py` and promote or roll back.

---

## Troubleshooting & Maintenance

### Suggestion bar isn't appearing
1. **Check the focused app:** Terminals, shells, and any app in `disabled_programs_extend` (e.g., `antigravity`, `ghostty`, `nvim`, `vim`) intentionally disable SmartComplete. Test in Firefox, an email client, or a plain text box.
2. **Check active input method:** Run `fcitx5-remote -n` — it should print `linuxcomplete`.
3. **Check `Shift_L` didn't toggle it off:** In `~/.config/fcitx5/config`, ensure `ActiveByDefault=True` and `[Hotkey/AltTriggerKeys]` is empty.
4. **Trace exact bypass reason:** Launch Fcitx5 with `LINUXCOMPLETE_DEBUG=1` to log once per input context which `ic->program()` or capability flag triggered bypass.

### Keyboard unexpectedly switched to Spanish (`latam`)
Check `~/.config/omarchy/keyboard-layouts`:
```bash
XKBLAYOUT=us
XKBVARIANT=
```
Then run `hyprctl reload`. You do not need `latam` enabled to type accents or Spanish words.

### NPU server isn't responding or fell back to CPU
```bash
systemctl --user status smartcomplete-npu.service
journalctl --user -u smartcomplete-npu.service -n 30 --no-pager
ls -l /dev/accel/accel0
```
If `/dev/accel/accel0` isn't readable/writable by your user:
```bash
sudo usermod -aG render "$USER"
sudo setfacl -m "u:${USER}:rw" /dev/accel/accel0
systemctl --user restart smartcomplete-npu.service
```
*(Log out and back in for the `render` group membership to apply permanently across reboots.)*

### Cleaning up unused Arch OpenVINO packages
If you set up the NPU server using the `uv` Python 3.12 venv (the default), you no longer need Arch's `openvino`, `openvino-genai`, or `openvino-intel-npu-plugin` packages (~150 MiB). **Keep** `intel-npu-driver` and `intel-npu-compiler`.
```bash
sudo pacman -Rns openvino-genai openvino-intel-npu-plugin openvino
```

### Resetting NPU cache or uninstalling
- Clear compiled NPU blob cache (rebuilds automatically on next start): `rm -rf ~/.cache/smartcomplete/openvino-npu-cache`
- Disable NPU server: `systemctl --user disable --now smartcomplete-npu.service`
- Remove model & venv (~1.1 GB): `rm -rf ~/.local/share/smartcomplete ~/.config/systemd/user/smartcomplete-npu.service`
- See also [`HOW_IT_WORKS.md`](HOW_IT_WORKS.md) (learning guide) and [`DECISIONS.md`](DECISIONS.md) (architecture decision log).
