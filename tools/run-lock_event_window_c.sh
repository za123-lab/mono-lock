#!/usr/bin/env bash
# 05 离线事件窗口：仅 C 主机编译与单测（WSL Ubuntu gcc / Linux bash，不依赖 Node）。
#
# 用法（仓库根目录或任意目录）：
#   bash tools/run-lock_event_window_c.sh
#   CC=clang bash tools/run-lock_event_window_c.sh
# 步骤：
#   1) 用 gcc/CC 以 -std=c11 -Wall -Wextra -Werror 编译真实 C 窗口与单测并运行；
#   2) 编译真实 C 桥测试替身 lock_event_window_fixture（供 C→Node→TCP 联调用）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

CC="${CC:-gcc}"
CFLAGS=(-std=c11 -Wall -Wextra -Werror -DLOCK_EVENT_WINDOW_HOST_TEST -I"${ROOT}/firmware/include")

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac

echo "[event-window][C] compiler: $(${CC} --version | head -1)"
TEST_BIN="${BUILD_DIR}/test_lock_event_window${EXE_SUFFIX}"
"${CC}" "${CFLAGS[@]}" \
    "${ROOT}/firmware/src/app/lock_event_window.c" \
    "${ROOT}/firmware/test/host/test_lock_event_window.c" \
    -o "${TEST_BIN}"
"${TEST_BIN}"

FIXTURE_BIN="${BUILD_DIR}/lock_event_window_fixture${EXE_SUFFIX}"
"${CC}" "${CFLAGS[@]}" \
    "${ROOT}/firmware/src/app/lock_event_window.c" \
    "${ROOT}/firmware/test/host/lock_event_window_bridge_fixture.c" \
    -o "${FIXTURE_BIN}"

echo "[event-window][C] C 单测全部通过；fixture 就绪: ${FIXTURE_BIN}"
