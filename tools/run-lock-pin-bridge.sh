#!/usr/bin/env bash
# Agent 03：L2 密码策略接入联合测试（真实 02 接口 + 03 策略 + 适配层）。
# 链接当前 main 的真实实现：02 lock_access.c、03 lock_pin_policy.c、主机文件存储 sim_store.c、
# 自适应层 lock_pin_bridge.c。不依赖 HAL / RTOS；不读取旧 a~d 工作树。
# 用法（仓库根目录）：bash tools/run-lock-pin-bridge.sh
# Windows 用 WSL：wsl -d Ubuntu-24.04 -- bash tools/run-lock-pin-bridge.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

CC="${CC:-gcc}"
CFLAGS=(
    -std=c11 -Wall -Wextra -Werror
    -DLOCK_ACCESS_HOST_TEST
    -DLOCK_PIN_POLICY_HOST_TEST
    -DLOCK_AUTH_HOST_TEST
    -DLOCK_PIN_BRIDGE_HOST_TEST
    -I"${ROOT}/firmware/include"
    -I"${ROOT}/firmware/test/host"
)

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac

SRC=(
    "${ROOT}/firmware/src/app/lock_access.c"
    "${ROOT}/firmware/src/app/lock_pin_policy.c"
    "${ROOT}/firmware/src/app/lock_deadline.c"
    "${ROOT}/firmware/src/app/lock_auth.c"
    "${ROOT}/firmware/src/app/lock_pin_bridge.c"
    "${ROOT}/firmware/test/host/sim_store.c"
    "${ROOT}/firmware/test/host/test_lock_pin_bridge.c"
)

BIN="${BUILD_DIR}/test_lock_pin_bridge${EXE_SUFFIX}"

echo "[pin-bridge] compiler: $(${CC} --version | head -1)"
"${CC}" "${CFLAGS[@]}" "${SRC[@]}" -o "${BIN}"
cd "${ROOT}" && "${BIN}"
