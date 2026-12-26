#!/usr/bin/env bash
# SIM-1 固件命令行模拟器构建/运行器（主机侧，WSL Ubuntu gcc）。
#
# 复用真实固件 C：lock_integ.c（-DLOCK_INTEG 编排）+ lock_auth/lock_access/lock_pin_policy/
# lock_pin_bridge/lock_alert/lock_alert_port/lock_event_window/rtc_time/key_input/
# keypad_matrix/rfid_card/hall_sensor/rgb_indicator/beep_timer/tts_catalog/lock_deadline。
# 仅用 firmware/test/sim/stub 下的替身头文件替换 BSP 采样、总线读卡、指纹查询、RTOS 通知、
# 串口与灯声输出。默认 include 顺序把 stub 排在正式 include 之前。
#
# 用法（在仓库根目录）：
#   bash tools/run-lock-sim.sh --test          # 跑 S1~S5 自动验收
#   bash tools/run-lock-sim.sh --interactive   # 交互命令行（每行一条 JSON）
#   bash tools/run-lock-sim.sh --build         # 仅编译
# Windows 用 WSL：wsl -d Ubuntu-24.04 -- bash tools/run-lock-sim.sh --test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/sim"
mkdir -p "${BUILD_DIR}"

CC="${CC:-gcc}"
CFLAGS=(
    -std=c11 -Wall -Wextra -Werror
    -DLOCK_INTEG
    -I"${ROOT}/firmware/test/sim/stub"
    -I"${ROOT}/firmware/test/sim"
    -I"${ROOT}/firmware/include"
)

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac

SRC=(
    "${ROOT}/firmware/src/app/lock_integ.c"
    "${ROOT}/firmware/src/app/lock_auth.c"
    "${ROOT}/firmware/src/app/lock_cred.c"
    "${ROOT}/firmware/src/app/lock_demo_config.c"
    "${ROOT}/firmware/src/app/lock_access.c"
    "${ROOT}/firmware/src/app/lock_pin_policy.c"
    "${ROOT}/firmware/src/app/lock_pin_bridge.c"
    "${ROOT}/firmware/src/app/lock_alert.c"
    "${ROOT}/firmware/src/app/lock_alert_port.c"
    "${ROOT}/firmware/src/app/rtc_time.c"
    "${ROOT}/firmware/src/app/lock_event_window.c"
    "${ROOT}/firmware/src/app/key_input.c"
    "${ROOT}/firmware/src/app/keypad_matrix.c"
    "${ROOT}/firmware/src/app/rfid_card.c"
    "${ROOT}/firmware/src/app/hall_sensor.c"
    "${ROOT}/firmware/src/app/rgb_indicator.c"
    "${ROOT}/firmware/src/app/beep_timer.c"
    "${ROOT}/firmware/src/app/tts_catalog.c"
    "${ROOT}/firmware/src/app/lock_deadline.c"
    "${ROOT}/firmware/test/sim/sim_core.c"
    "${ROOT}/firmware/test/sim/sim_main.c"
)

MODE="${1:---interactive}"
BIN="${BUILD_DIR}/lock_sim${EXE_SUFFIX}"

echo "[sim] compiler: $(${CC} --version | head -1)"
"${CC}" "${CFLAGS[@]}" "${SRC[@]}" -o "${BIN}"

case "${MODE}" in
    --build)
        echo "[sim] built ${BIN}"
        ;;
    --test)
        "${BIN}" --test
        ;;
    --interactive)
        "${BIN}" --interactive
        ;;
    *)
        echo "用法: $0 [--test|--interactive|--build]" >&2
        exit 2
        ;;
esac
