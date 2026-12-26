#!/usr/bin/env bash
# Agent 03：临时密码与虚位密码策略独立主机测试（WSL Ubuntu gcc）。
# 沿用 tools/run-native-tests.sh 的编译参数，不依赖 HAL / RTOS。
# 用法（在仓库根目录）：bash tools/run-lock_pin_policy.sh
# Windows 用 WSL：wsl -d Ubuntu-24.04 -- bash tools/run-lock_pin_policy.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

CC="${CC:-gcc}"
CFLAGS=(
    -std=c11 -Wall -Wextra -Werror
    -DLOCK_PIN_POLICY_HOST_TEST
    -DLOCK_AUTH_HOST_TEST
    -I"${ROOT}/firmware/include"
)

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac

SRC=(
    "${ROOT}/firmware/src/app/lock_pin_policy.c"
    "${ROOT}/firmware/src/app/lock_auth.c"
    "${ROOT}/firmware/src/app/lock_deadline.c"
    "${ROOT}/firmware/src/app/key_input.c"
    "${ROOT}/firmware/test/host/test_lock_pin_policy.c"
)

BIN="${BUILD_DIR}/test_lock_pin_policy${EXE_SUFFIX}"

echo "[pin-policy] compiler: $(${CC} --version | head -1)"
"${CC}" "${CFLAGS[@]}" "${SRC[@]}" -o "${BIN}"
"${BIN}"
