#!/usr/bin/env bash
set -euo pipefail

# Sets up the battery-friendly Intel NPU OpenVINO GenAI server for SmartComplete
# (and any other local tool/agent that speaks OpenAI HTTP on 127.0.0.1:11439).

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODEL_REPO="${SMARTCOMPLETE_NPU_HF_REPO:-llmware/llama-3.2-1b-instruct-npu-ov}"
MODEL_DIR="${HOME}/.local/share/smartcomplete/models/llama-3.2-1b-npu-ov"
INSTALL_DIR="${HOME}/.local/share/smartcomplete"
UNIT_DIR="${HOME}/.config/systemd/user"
PORT="${SMARTCOMPLETE_NPU_PORT:-11439}"

echo "[1/6] Installing Intel NPU driver packages + uv..."
# Note: Arch's extra/openvino-intel-npu-plugin is compiled without -mavx2 and fails during
# inference (util_xarch.cpp:1538). We install Intel's official AVX2-enabled openvino-genai
# wheel in an isolated Python 3.12 venv via uv instead.
sudo pacman -S --needed intel-npu-driver intel-npu-compiler uv
echo "  Granting ${USER} access to Intel NPU (/dev/accel/accel0 via render group)..."
sudo usermod -aG render "${USER}"
if [ -e /dev/accel/accel0 ]; then
    sudo setfacl -m "u:${USER}:rw" /dev/accel/accel0 || true
fi

echo "[2/6] Provisioning isolated Python 3.12 venv with Intel's AVX2 openvino-genai wheel..."
mkdir -p "${MODEL_DIR}" "${INSTALL_DIR}" "${UNIT_DIR}"
if [ ! -x "${INSTALL_DIR}/venv/bin/python" ]; then
    uv venv --python 3.12 "${INSTALL_DIR}/venv"
fi
uv pip install --python "${INSTALL_DIR}/venv/bin/python" openvino-genai

echo "[3/6] Downloading ${MODEL_REPO} (~700 MB INT4 NPU-optimized) to ${MODEL_DIR}..."
if [ -f "${MODEL_DIR}/openvino_model.xml" ]; then
    echo "  Model already present at ${MODEL_DIR}, skipping download."
else
    /usr/bin/python3 - "${MODEL_REPO}" "${MODEL_DIR}" <<'PY'
import json
import sys
import urllib.request
from pathlib import Path

repo, dest = sys.argv[1], Path(sys.argv[2])
api_url = f"https://huggingface.co/api/models/{repo}"
with urllib.request.urlopen(api_url, timeout=30) as resp:
    meta = json.loads(resp.read().decode("utf-8"))
files = [s["rfilename"] for s in meta.get("siblings", []) if not s["rfilename"].endswith(".md")]
if not files:
    raise SystemExit(f"No files found in Hugging Face repo {repo}")
for fname in files:
    out = dest / fname
    out.parent.mkdir(parents=True, exist_ok=True)
    if out.exists() and out.stat().st_size > 0:
        continue
    url = f"https://huggingface.co/{repo}/resolve/main/{fname}"
    print(f"  Fetching {fname} ...")
    urllib.request.urlretrieve(url, out)
PY
fi

echo "[4/6] Installing server script and systemd user service..."
install -m 0755 "${SCRIPT_DIR}/npu_autocomplete_server.py" "${INSTALL_DIR}/npu_autocomplete_server.py"
install -m 0644 "${SCRIPT_DIR}/smartcomplete-npu.service" "${UNIT_DIR}/smartcomplete-npu.service"
systemctl --user daemon-reload
systemctl --user enable --now smartcomplete-npu.service

echo "[5/6] Waiting for http://127.0.0.1:${PORT}/health ..."
HEALTH_OK=0
for i in $(seq 1 45); do
    if curl --noproxy 127.0.0.1 -sf "http://127.0.0.1:${PORT}/health" >/dev/null 2>&1; then
        HEALTH_OK=1
        break
    fi
    sleep 1
done
if [ "${HEALTH_OK}" -ne 1 ]; then
    echo "ERROR: smartcomplete-npu.service did not become healthy within 45s." >&2
    journalctl --user -u smartcomplete-npu.service -n 20 --no-pager >&2 || true
    exit 1
fi
curl --noproxy 127.0.0.1 -sf "http://127.0.0.1:${PORT}/health" && echo

echo "[6/6] Measuring synthetic EN/ES completion latency (p50/p95)..."
/usr/bin/python3 - "${PORT}" <<'PY'
import json, statistics, sys, time, urllib.request

port = sys.argv[1]
url = f"http://127.0.0.1:{port}/v1/completions"
opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
prompts = [
    "I will see you ",
    "Thank you so much for ",
    "Looking forward to ",
    "Nos vemos ",
    "Muchas gracias por ",
    "Buenos días, ¿cómo ",
] * 2

latencies_ms = []
for p in prompts:
    body = json.dumps({"prompt": p, "max_tokens": 8, "temperature": 0.0, "stop": ["\n", "."]}).encode()
    req = urllib.request.Request(url, data=body, headers={"Content-Type": "application/json"})
    t0 = time.perf_counter()
    with opener.open(req, timeout=15) as resp:
        data = json.loads(resp.read().decode())
    dt = (time.perf_counter() - t0) * 1000.0
    latencies_ms.append(dt)
    text = data["choices"][0]["text"]
    print(f"  {dt:6.1f} ms | {p!r} -> {text!r}")

latencies_ms.sort()
p50 = statistics.median(latencies_ms)
p95 = latencies_ms[min(len(latencies_ms) - 1, int(len(latencies_ms) * 0.95))]
print(f"Summary: p50={p50:.1f} ms, p95={p95:.1f} ms")
PY

cat <<EOF

Done! To enable Hex-style generative continuations in SmartComplete, add these keys
to ~/.config/linuxcomplete/linuxcomplete.conf and restart omarchy-fcitx5.service:

  "ai_rerank_enabled": true,
  "ai_mode": "generate",
  "ai_max_words": 3,
  "ai_model": "llama-3.2-1b-npu-ov",
  "ai_api_base": "http://127.0.0.1:${PORT}/v1",
  "ai_debounce_ms": 90,
  "ai_timeout_ms": 800
EOF
