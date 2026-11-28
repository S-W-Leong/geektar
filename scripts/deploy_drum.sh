#!/usr/bin/env bash
# Render & deploy any drum voice (kick, snare, chh, ohh, clap, tom_hi, tom_lo, crash)
# onto an ESP-Mosaico node with zero recompilation!
#
# Usage:
#   ./scripts/deploy_drum.sh <pod-suffix> <role-label> <pad> [--render-only]
#
# Examples:
#   ./scripts/deploy_drum.sh kick   drum-kick   kick
#   ./scripts/deploy_drum.sh snare  drum-snare  snare
#   ./scripts/deploy_drum.sh chh    drum-chh    chh
#   ./scripts/deploy_drum.sh crash  drum-crash  crash
#
# Optional env vars:
#   KUBECTL_CONTEXT=mosaico   (default: mosaico)
#   IMU_EN=1                  (default: 1)
set -euo pipefail

if [[ $# -lt 3 ]]; then
  echo "usage: $0 <pod-suffix> <role-label> <pad> [--render-only]" >&2
  echo "  pads: kick | snare | chh | ohh | clap | tom_hi | tom_lo | crash" >&2
  exit 2
fi

SUFFIX="$1"
ROLE="$2"
PAD="$3"
RENDER_ONLY="${4:-}"
CTX="${KUBECTL_CONTEXT:-mosaico}"
IMU_EN="${IMU_EN:-1}"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WASM="${ROOT}/build/geektar-mosaico-drum.wasm"
TMPL="${ROOT}/manifests/geektar-mosaico-drum.yaml"
OUT="${ROOT}/build/geektar-drum-${SUFFIX}.yaml"
POD_NAME="geektar-drum-${SUFFIX}"

if [[ ! -f "${WASM}" ]]; then
  make -C "${ROOT}" mosaico-drum
fi

python3 - "${TMPL}" "${WASM}" "${OUT}" "${POD_NAME}" "${ROLE}" "${PAD}" "${IMU_EN}" <<'PY'
import base64, os, sys
tmpl, wasm, out, pod_name, role, pad, imu_en = sys.argv[1:8]
b64 = base64.b64encode(open(wasm, "rb").read()).decode("ascii")
s = open(tmpl).read()
s = s.replace('"@geektar-mosaico-drum.wasm"', '"' + b64 + '"')
s = s.replace("name: geektar-drum-kick", f"name: {pod_name}")
s = s.replace("role: drum-kick", f"role: {role}")
s = s.replace("geektar.io/role: drum-kick", f"geektar.io/role: {role}")
s = s.replace('value: "kick"', f'value: "{pad}"')
s = s.replace('(kick)', f'({pad})')
s = s.replace('name: IMU_EN\n          value: "1"', f'name: IMU_EN\n          value: "{imu_en}"')
open(out, "w").write(s)
print(f"rendered {out} ({os.path.getsize(out)} B, pad={pad}, role={role}, wasm={os.path.getsize(wasm)} B)")
PY

if [[ "${RENDER_ONLY}" == "--render-only" ]]; then
  exit 0
fi

echo "deploying ${POD_NAME} (pad=${PAD}, role=${ROLE}) via kubectl --context ${CTX}..."
kubectl --context "${CTX}" delete pod "${POD_NAME}" --ignore-not-found=true >/dev/null 2>&1 || true
kubectl --context "${CTX}" delete svc "${POD_NAME}" --ignore-not-found=true >/dev/null 2>&1 || true
kubectl --context "${CTX}" create -f "${OUT}"
kubectl --context "${CTX}" get pod "${POD_NAME}" -o wide
