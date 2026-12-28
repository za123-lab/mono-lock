#!/usr/bin/env bash
# 门久开告警端到端主机测试运行器（Agent C，docs/43C C01/C02/C04 固件侧）。
# 复用真实 lock_integ 编排 + lock_alert/lock_alert_port/lock_event_window，SIM 内存替身驱动门态。
# 用法（仓库根）：bash tools/run-lock-door-long.sh
# Windows 用 WSL：wsl -e bash tools/run-lock-door-long.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

CC="${CC:-gcc}"
CFLAGS=(-std=c11 -Wall -Wextra -Werror
    -I"${ROOT}/firmware/test/sim/stub"
    -I"${ROOT}/firmware/test/sim"
    -I"${ROOT}/firmware/include")

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac

BIN="${BUILD_DIR}/test_lock_integ_door_long${EXE_SUFFIX}"

echo "[door-long] compiler: $(${CC} --version | head -1)"
"${CC}" "${CFLAGS[@]}" -DLOCK_INTEG \
    "${ROOT}/firmware/src/app/lock_auth.c" \
    "${ROOT}/firmware/src/app/lock_cred.c" \
    "${ROOT}/firmware/src/app/lock_demo_config.c" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/src/app/lock_pin_policy.c" \
    "${ROOT}/firmware/src/app/lock_pin_bridge.c" \
    "${ROOT}/firmware/src/app/lock_alert.c" \
    "${ROOT}/firmware/src/app/lock_alert_port.c" \
    "${ROOT}/firmware/src/app/rtc_time.c" \
    "${ROOT}/firmware/src/app/lock_event_window.c" \
    "${ROOT}/firmware/src/app/key_input.c" \
    "${ROOT}/firmware/src/app/keypad_matrix.c" \
    "${ROOT}/firmware/src/app/rfid_card.c" \
    "${ROOT}/firmware/src/app/hall_sensor.c" \
    "${ROOT}/firmware/src/app/rgb_indicator.c" \
    "${ROOT}/firmware/src/app/beep_timer.c" \
    "${ROOT}/firmware/src/app/tts_catalog.c" \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/test/sim/sim_core.c" \
    "${ROOT}/firmware/test/host/test_lock_integ_door_long.c" \
    -o "${BIN}"
"${BIN}"