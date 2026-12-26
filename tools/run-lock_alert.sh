#!/usr/bin/env bash
# 门久开提醒/异常锁定报警/蜂鸣节奏/夜间勿扰 主机测试运行器（Agent 04，docs/27 §5 C1~C4）。
#
# 复用真实固件 C：lock_alert.c + lock_auth.c（LOCK_ALERT_HOST_TEST / LOCK_AUTH_HOST_TEST），
# 逐毫秒注入时钟并打印可复核的事件时间线；不链接 HAL/RTOS，不使用任何引脚。
#
# 用法（在仓库根目录）：
#   bash tools/run-lock_alert.sh
# Windows 用 WSL：wsl -d Ubuntu-24.04 -- bash tools/run-lock_alert.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

CC="${CC:-gcc}"
CFLAGS=(-std=c11 -Wall -Wextra -Werror -I"${ROOT}/firmware/include")

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac

BIN="${BUILD_DIR}/test_lock_alert${EXE_SUFFIX}"

echo "[lock_alert] compiler: $(${CC} --version | head -1)"
"${CC}" "${CFLAGS[@]}" \
    -DLOCK_ALERT_HOST_TEST \
    -DLOCK_AUTH_HOST_TEST \
    "${ROOT}/firmware/src/app/lock_alert.c" \
    "${ROOT}/firmware/src/app/lock_auth.c" \
    "${ROOT}/firmware/test/host/test_lock_alert.c" \
    -o "${BIN}"
"${BIN}"
