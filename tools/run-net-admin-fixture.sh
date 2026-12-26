#!/usr/bin/env bash
# v0.4.0/N1、N3 主机互通 fixture 构建器：真实 lock_integ + SIM 管理桥。
# 与 run-sim-event-replay.sh 同源，只替换入口为 firmware/test/host/net_admin_fixture.c。
# 用法：bash tools/run-net-admin-fixture.sh [--selftest]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/sim"
mkdir -p "${BUILD_DIR}"

CC_BIN="${CC:-}"
if [ -z "${CC_BIN}" ]; then
    for cand in gcc cc clang \
        "/d/Qt/Tools/mingw1120_64/bin/gcc.exe" \
        "/d/Program Files/RedPanda-Cpp/mingw64/bin/gcc.exe" \
        "/d/Program Files (x86)/Dev-Cpp/MinGW64/bin/gcc.exe"; do
        if command -v "${cand}" >/dev/null 2>&1 || [ -x "${cand}" ]; then
            CC_BIN="${cand}"
            break
        fi
    done
fi
if [ -z "${CC_BIN}" ]; then
    echo "[net-admin] no host C compiler found (set CC=...)" >&2
    exit 2
fi

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*) EXE_SUFFIX=".exe" ;;
    *) EXE_SUFFIX="" ;;
esac
BIN="${BUILD_DIR}/net_admin_fixture${EXE_SUFFIX}"

SRC=(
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
    "${ROOT}/firmware/test/host/net_admin_fixture.c"
)

rm -f "${BIN}"
"${CC_BIN}" -std=c11 -Wall -Wextra -Werror -DLOCK_INTEG \
    -I"${ROOT}/firmware/test/sim/stub" \
    -I"${ROOT}/firmware/test/sim" \
    -I"${ROOT}/firmware/include" \
    "${SRC[@]}" -o "${BIN}"
echo "[net-admin] fixture: ${BIN}"

if [ "${1:---build}" = "--selftest" ]; then
    printf 'PING\nSTAT\nADMIN_STATUS\nQUIT\n' | "${BIN}"
fi
