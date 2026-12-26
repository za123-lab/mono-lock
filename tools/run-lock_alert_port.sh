#!/usr/bin/env bash
# 整机适配层 lock_alert_port 主机测试运行器（Agent 04，docs/27 §5 C1~C4、docs/30 L3）。
#
# 复用真实固件 C：lock_alert_port.c + lock_alert.c + lock_auth.c + hall_sensor.c + rtc_time.c，
# 用真实门态/锁定状态机与 rtc 日历换算驱动适配层，逐拍打印可复核事件时间线；不链接 HAL/RTOS，
# 不使用任何引脚。
#
# 用法（在仓库根目录）：
#   bash tools/run-lock_alert_port.sh
# Windows 用 WSL：wsl -d Ubuntu-24.04 -- bash tools/run-lock_alert_port.sh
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

BIN="${BUILD_DIR}/test_lock_alert_port${EXE_SUFFIX}"

echo "[lock_alert_port] compiler: $(${CC} --version | head -1)"
"${CC}" "${CFLAGS[@]}" \
    -DLOCK_ALERT_HOST_TEST \
    -DLOCK_AUTH_HOST_TEST \
    "${ROOT}/firmware/src/app/lock_alert_port.c" \
    "${ROOT}/firmware/src/app/lock_alert.c" \
    "${ROOT}/firmware/src/app/lock_auth.c" \
    "${ROOT}/firmware/src/app/hall_sensor.c" \
    "${ROOT}/firmware/src/app/rtc_time.c" \
    "${ROOT}/firmware/test/host/test_lock_alert_port.c" \
    -o "${BIN}"
"${BIN}"
