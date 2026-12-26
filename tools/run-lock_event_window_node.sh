#!/usr/bin/env bash
# 05 离线事件窗口：仅 Node 适配层与 C→Node→TCP 联调测试（Windows Node 主机执行）。
#
# 用法（仓库根目录或任意目录）：
#   bash tools/run-lock_event_window_node.sh
#   CC=<主机 C 编译器> bash tools/run-lock_event_window_node.sh   # 无预编译 fixture 时构建
#
# 与 WSL/Linux 的 C 步骤（tools/run-lock_event_window_c.sh）独立：本脚本只需要
# Node 与可执行的同平台 lock_event_window_fixture（可用 CC 现场构建）。
# 若在 WSL 内运行且无 Node，会明确报错退出 127，不影响 C 步骤独立通过。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

if ! command -v node >/dev/null 2>&1; then
    echo "[event-window][Node] 未找到 node。请在本机 Node 环境（如 Windows Git Bash）运行本脚本；" >&2
    echo "[event-window][Node] 仅跑 C 单测请用 bash tools/run-lock_event_window_c.sh。" >&2
    exit 127
fi

EXE_SUFFIX=""
ROOT_WIN="${ROOT}"
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*)
        EXE_SUFFIX=".exe"
        ROOT_WIN="$(cd "${ROOT}" && pwd -W 2>/dev/null || echo "${ROOT}")"
        ;;
esac
FIXTURE_BIN="${BUILD_DIR}/lock_event_window_fixture${EXE_SUFFIX}"

build_fixture() {
    local cc="$1"
    echo "[event-window][Node] 构建 C fixture: ${cc}"
    "${cc}" -std=c11 -Wall -Wextra -Werror -I"${ROOT}/firmware/include" \
        "${ROOT}/firmware/src/app/lock_event_window.c" \
        "${ROOT}/firmware/test/host/lock_event_window_bridge_fixture.c" \
        -o "${FIXTURE_BIN}"
}

if [ -n "${LOCK_EVENT_FIXTURE:-}" ]; then
    if [ ! -x "${LOCK_EVENT_FIXTURE}" ]; then
        echo "[event-window][Node] LOCK_EVENT_FIXTURE 不可执行: ${LOCK_EVENT_FIXTURE}" >&2
        exit 2
    fi
elif [ -n "${CC:-}" ]; then
    build_fixture "${CC}"
elif [ -x "${FIXTURE_BIN}" ]; then
    echo "[event-window][Node] 复用已构建 fixture: ${FIXTURE_BIN}"
else
    HOST_CC=""
    for cand in gcc cc clang; do
        if command -v "${cand}" >/dev/null 2>&1; then HOST_CC="${cand}"; break; fi
    done
    if [ -z "${HOST_CC}" ]; then
        echo "[event-window][Node] 缺少同平台 C 编译器与 fixture: ${FIXTURE_BIN}" >&2
        echo "[event-window][Node] 请先执行 CC=<编译器> bash tools/run-lock_event_window_node.sh，或在 Windows 用 zig cc 等构建该 fixture。" >&2
        exit 2
    fi
    build_fixture "${HOST_CC}"
fi

export LOCK_EVENT_FIXTURE="${ROOT_WIN}/firmware/build/native/lock_event_window_fixture${EXE_SUFFIX}"

echo "[event-window][Node] node $(node --version)"
node --check "${ROOT}/server/src/sim-sync.js"
node --test "${ROOT}/server/test/sim-sync.test.js" "${ROOT}/server/test/sim-sync-c-bridge.test.js"

echo "[event-window][Node] Node 适配与真实 C→Node→TCP 联调测试全部通过"
