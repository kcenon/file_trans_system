#!/usr/bin/env bash
# Continuous soak driver for file_trans_system (Tier A CI diagnostic & Tier B 24h Docker soak).
# Cycles core chunk, checksum, bandwidth, protocol, and pipeline unit tests until SIGTERM/SIGINT.
set -euo pipefail
trap '' PIPE

BUILD_DIR="${1:-build}"
UNIT_BIN="${BUILD_DIR}/bin/file_trans_unit_tests"

if [[ ! -x "${UNIT_BIN}" ]]; then
  echo "Error: soak binary not found: ${UNIT_BIN}" >&2
  exit 2
fi

STOP=0
CHILD_PID=""
handle_stop() {
  STOP=1
  if [[ -n "${CHILD_PID}" ]]; then
    kill -TERM "${CHILD_PID}" 2>/dev/null || true
  fi
}
trap handle_stop TERM INT

run_step() {
  "$@" > /dev/null &
  CHILD_PID=$!
  local rc=0
  wait "${CHILD_PID}" || rc=$?
  CHILD_PID=""
  if [[ "${STOP}" -ne 0 ]]; then
    return 0
  fi
  return "${rc}"
}

ITER=0
while [[ "${STOP}" -eq 0 ]]; do
  ITER=$((ITER + 1))
  run_step "${UNIT_BIN}" --gtest_filter='*Chunk*:*Checksum*:*Bandwidth*:*Protocol*:*Quota*'
  if (( ITER % 10 == 0 )); then
    echo "[soak] completed ${ITER} iterations"
  fi
done

echo "[soak] clean shutdown after ${ITER} iterations"
exit 0
