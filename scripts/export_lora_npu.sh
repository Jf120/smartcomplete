#!/usr/bin/env bash
set -euo pipefail

# Phase 5C: Local LoRA fine-tune -> merge -> OpenVINO symmetric INT4 export for Intel NPU 4.
# Keeps llama-3.2-1b-base-npu-ov untouched for instant rollback.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CORPUS="${SMARTCOMPLETE_CORPUS:-${HOME}/.local/share/smartcomplete/training/corpus.jsonl}"
BASE_MODEL="${SMARTCOMPLETE_BASE_MODEL:-unsloth/Llama-3.2-1B}"
PERSONAL_DIR="${HOME}/.local/share/smartcomplete/models/llama-3.2-1b-personal-npu-ov"
CACHE_DIR="${HOME}/.cache/smartcomplete/openvino-npu-cache"
MIN_SAMPLES="${SMARTCOMPLETE_MIN_SAMPLES:-500}"
EXTRA_ARGS=("$@")

echo "[1/5] Checking local training corpus readiness..."
/usr/bin/python3 "${SCRIPT_DIR}/train_lora.py" --corpus "${CORPUS}" --min-samples "${MIN_SAMPLES}" --dry-run "${EXTRA_ARGS[@]}"

if [[ " ${EXTRA_ARGS[*]} " != *" --allow-small "* ]]; then
    SAMPLE_COUNT="$(/usr/bin/python3 "${SCRIPT_DIR}/train_lora.py" --corpus "${CORPUS}" --min-samples "${MIN_SAMPLES}" --dry-run "${EXTRA_ARGS[@]}" | awk '/^Samples:/{print $2}')"
    if [ "${SAMPLE_COUNT:-0}" -lt "${MIN_SAMPLES}" ]; then
        echo "ERROR: Corpus has ${SAMPLE_COUNT:-0} samples (< ${MIN_SAMPLES}). Pass --allow-small to override." >&2
        exit 2
    fi
fi

WORK_DIR="$(mktemp -d /tmp/ov-lora-venv-XXXXXX)"
MERGED_DIR="${WORK_DIR}/merged"
VENV_DIR="${WORK_DIR}/venv"
trap 'rm -rf "${WORK_DIR}"' EXIT

echo "[2/5] Provisioning ephemeral training/export venv (${VENV_DIR})..."
uv venv --python 3.12 "${VENV_DIR}"
# Pin torch==2.8.0+cpu because torch>=2.16 removed torch.jit.trace required by optimum-intel.
uv pip install --python "${VENV_DIR}/bin/python" \
    --extra-index-url https://download.pytorch.org/whl/cpu \
    "torch==2.8.0+cpu" transformers peft accelerate "optimum-intel[openvino]" nncf

echo "[3/5] Running LoRA fine-tuning & merge..."
"${VENV_DIR}/bin/python" "${SCRIPT_DIR}/train_lora.py" \
    --corpus "${CORPUS}" \
    --base-model "${BASE_MODEL}" \
    --output-dir "${MERGED_DIR}" \
    --min-samples "${MIN_SAMPLES}" \
    "${EXTRA_ARGS[@]}"

echo "[4/5] Exporting merged checkpoint to symmetric INT4 OpenVINO IR..."
mkdir -p "$(dirname "${PERSONAL_DIR}")"
rm -rf "${PERSONAL_DIR}.new"
"${VENV_DIR}/bin/optimum-cli" export openvino \
    --model "${MERGED_DIR}" \
    --task text-generation-with-past \
    --weight-format int4 --sym --group-size -1 --ratio 1.0 \
    "${PERSONAL_DIR}.new"
rm -rf "${PERSONAL_DIR}"
mv "${PERSONAL_DIR}.new" "${PERSONAL_DIR}"

echo "[5/5] Smoke-testing personal model on Intel NPU 4..."
"${HOME}/.local/share/smartcomplete/venv/bin/python" - "${PERSONAL_DIR}" "${CACHE_DIR}" <<'PY'
import sys, time
import openvino_genai as ov_genai

model_dir, cache_dir = sys.argv[1], sys.argv[2]
t0 = time.perf_counter()
pipe = ov_genai.LLMPipeline(model_dir, "NPU", CACHE_DIR=cache_dir, MAX_PROMPT_LEN=128, MIN_RESPONSE_LEN=16)
print(f"Loaded personal model on NPU in {time.perf_counter() - t0:.2f}s")
cfg = ov_genai.GenerationConfig()
cfg.max_new_tokens = 4
cfg.do_sample = False
cfg.apply_chat_template = False
for p in ("I will see you", "Muchas gracias por"):
    res = pipe.generate([p], cfg)
    print(f"  {p!r} -> {res.texts[0]!r}")
PY

cat <<EOF

Done! Your base model (llama-3.2-1b-base-npu-ov) was kept intact for rollback.

To promote your personal model:
  1. Point ~/.config/systemd/user/smartcomplete-npu.service at:
     --model-dir %h/.local/share/smartcomplete/models/llama-3.2-1b-personal-npu-ov
     --model-name llama-3.2-1b-personal-npu-ov
  2. systemctl --user daemon-reload && systemctl --user restart smartcomplete-npu.service
  3. A/B benchmark: /usr/bin/python3 ${SCRIPT_DIR}/eval_npu_completions.py
  4. Update "ai_model": "llama-3.2-1b-personal-npu-ov" in ~/.config/linuxcomplete/linuxcomplete.conf

To roll back anytime, point smartcomplete-npu.service back to llama-3.2-1b-base-npu-ov.
EOF
