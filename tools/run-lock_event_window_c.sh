#!/usr/bin/env bash
# 05 离线事件窗口：仅 C 主机编译与单测（WSL Ubuntu gcc / Linux bash，不依赖 Node）。
#
# 用法（仓库根目录或任意目录）：
#   bash tools/run-lock_event_window_c.sh
#   CC=clang bash tools/run-lock_event_window_c.sh
# 步骤（工具链统一层 tools/host-cc.sh）：
#   1) 用 gcc/CC 以 -std=c11 -Wall -Wextra -Werror -DLOCK_EVENT_WINDOW_HOST_TEST
#      编译真实 C 窗口与单测并运行；
#   2) 编译真实 C 桥测试替身 lock_event_window_fixture（供 C→Node→TCP 联调用）。
# 跨环境：Windows 无本机 gcc 时自动自举进 WSL(Ubuntu) 编译 Linux 产物。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

# shellcheck source=tools/host-cc.sh
. "${ROOT}/tools/host-cc.sh"

host_cc_check_scripts "${ROOT}/tools/host-cc.sh" "${ROOT}/tools/run-lock_event_window_c.sh"

if [ "$(host_cc_mode)" = "wsl" ]; then
    host_cc_bootstrap_wsl "tools/run-lock_event_window_c.sh" "$@"
    exit $?
fi

MODE="$(host_cc_mode)"
if [ "${MODE}" = "none" ]; then
    echo "[event-window][C] 未找到 C 编译器；请设置 CC=<gcc|cc|clang>，或安装 WSL Ubuntu gcc。" >&2
    exit 2
fi

CC="$(host_cc_pick)"
EXE_SUFFIX="$(host_cc_exe_suffix)"
mapfile -t CFLAGS < <(host_cc_cflags_event_window)
CFLAGS+=(-I"${ROOT}/firmware/include")

echo "[event-window][C] mode: ${MODE}, compiler: $(${CC} --version | head -1)"
TEST_BIN="${BUILD_DIR}/test_lock_event_window${EXE_SUFFIX}"
rm -f "${TEST_BIN}"
"${CC}" "${CFLAGS[@]}" \
    "${ROOT}/firmware/src/app/lock_event_window.c" \
    "${ROOT}/firmware/test/host/test_lock_event_window.c" \
    -o "${TEST_BIN}"
"${TEST_BIN}"

FIXTURE_BIN="${BUILD_DIR}/lock_event_window_fixture${EXE_SUFFIX}"
rm -f "${FIXTURE_BIN}"
"${CC}" "${CFLAGS[@]}" \
    "${ROOT}/firmware/src/app/lock_event_window.c" \
    "${ROOT}/firmware/test/host/lock_event_window_bridge_fixture.c" \
    -o "${FIXTURE_BIN}"

echo "[event-window][C] C 单测全部通过；fixture 就绪: ${FIXTURE_BIN}"
