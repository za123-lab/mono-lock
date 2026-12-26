#!/usr/bin/env bash
# 05 离线事件窗口：Node 适配层与 C→Node→TCP 联调测试（Windows Git Bash / Linux / WSL）。
#
# 用法（仓库根目录或任意目录）：
#   bash tools/run-lock_event_window_node.sh
#   CC=<主机 C 编译器> bash tools/run-lock_event_window_node.sh   # 指定编译器现场构建同平台 fixture
#
# 说明：C→Node→TCP 用例（C-B1~B3）必须使用与当前 Node 同平台的可执行 fixture，
# 禁止在 Windows Node 上误用 WSL 编译的 ELF（反之亦然）；默认优先现场构建或复用
# 带正确后缀的 fixture。C-B1~B3 若被跳过，本脚本直接判失败退出非 0。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

if ! command -v node >/dev/null 2>&1; then
    echo "[event-window][Node] 未找到 node。请在本机 Node 环境运行本脚本；" >&2
    echo "[event-window][Node] 仅跑 C 单测请用 bash tools/run-lock_event_window_c.sh。" >&2
    exit 127
fi

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac
FIXTURE_BIN="${BUILD_DIR}/lock_event_window_fixture${EXE_SUFFIX}"

build_fixture() {
    local cc="$1"
    echo "[event-window][Node] 构建 C fixture: ${cc}"
    "${cc}" -std=c11 -Wall -Wextra -Werror -DLOCK_EVENT_WINDOW_HOST_TEST \
        -I"${ROOT}/firmware/include" \
        "${ROOT}/firmware/src/app/lock_event_window.c" \
        "${ROOT}/firmware/test/host/lock_event_window_bridge_fixture.c" \
        -o "${FIXTURE_BIN}"
}

if [ -n "${LOCK_EVENT_FIXTURE:-}" ]; then
    if [ ! -x "${LOCK_EVENT_FIXTURE}" ]; then
        echo "[event-window][Node] LOCK_EVENT_FIXTURE 不可执行: ${LOCK_EVENT_FIXTURE}" >&2
        exit 2
    fi
    EXPORT_FIXTURE="${LOCK_EVENT_FIXTURE}"
    case "${OSTYPE:-}" in
        msys*|cygwin*|win32*)
            EXPORT_FIXTURE="$(cd "$(dirname "${EXPORT_FIXTURE}")" && pwd -W 2>/dev/null || pwd)/$(basename "${EXPORT_FIXTURE}")"
            ;;
    esac
else
    if [ -n "${CC:-}" ]; then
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
            echo "[event-window][Node] 请用 CC=<编译器> bash tools/run-lock_event_window_node.sh 现场构建。" >&2
            exit 2
        fi
        build_fixture "${HOST_CC}"
    fi
    EXPORT_FIXTURE="${FIXTURE_BIN}"
    case "${OSTYPE:-}" in
        msys*|cygwin*|win32*)
            EXPORT_FIXTURE="$(cd "$(dirname "${FIXTURE_BIN}")" && pwd -W 2>/dev/null || pwd)/$(basename "${FIXTURE_BIN}")"
            ;;
    esac
fi

export LOCK_EVENT_FIXTURE="${EXPORT_FIXTURE}"

echo "[event-window][Node] fixture: ${LOCK_EVENT_FIXTURE}"
echo "[event-window][Node] node $(node --version)"
node --check "${ROOT}/server/src/sim-sync.js"
TAP_OUT="${BUILD_DIR}/event_window_node.tap"
node --test "${ROOT}/server/test/sim-sync.test.js" "${ROOT}/server/test/sim-sync-c-bridge.test.js" | tee "${TAP_OUT}"

if ! grep -q '^# skipped 0' "${TAP_OUT}" || ! grep -q '^# fail 0' "${TAP_OUT}"; then
    echo "[event-window][Node] 失败：存在跳过或失败用例（C-B1~B3 不允许跳过）。" >&2
    grep -E '^# (tests|pass|fail|skipped)' "${TAP_OUT}" >&2 || true
    exit 1
fi

echo "[event-window][Node] Node 适配与真实 C→Node→TCP 联调测试全部通过（跳过 0）"
