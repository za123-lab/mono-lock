#!/usr/bin/env bash
# 05 离线事件窗口：Node 适配层 + 真实 C→Node→TCP 联调（含真实整机事件源回放）。
#
# 用法（仓库根目录或任意目录）：
#   bash tools/run-lock_event_window_node.sh
#   CC=<主机 C 编译器> bash tools/run-lock_event_window_node.sh   # 指定编译器现场构建同平台 fixture
#
# 覆盖三组 Node 用例（均要求 0 跳过、0 失败）：
#   - sim-sync.test.js              纯 JS 协议适配（不依赖 C fixture）；
#   - sim-sync-c-bridge.test.js     C-B1~B3：手工 RECORD 事件窗口 → Node → 真实 TCP 网关；
#   - sim-sync-sim-source.test.js   真实 lock_integ 认证 → 事件窗口 → Node → 真实 TCP 网关。
#
# 跨环境（工具链统一层 tools/host-cc.sh）：
#   - Linux / WSL 内：本机 gcc 编译同平台 fixture，Node 直接运行；
#   - Windows Git Bash 且无本机 gcc：C fixture 由 WSL(Ubuntu) gcc 编成 Linux ELF，
#     Windows 侧 Node 经 tools/sim-wsl-spawn-preload.cjs 用 wsl 运行同一 ELF。
# 任一 C→Node 用例被跳过或失败，本脚本直接判失败并以非 0 退出。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
SIM_BUILD_DIR="${ROOT}/firmware/build/sim"
mkdir -p "${BUILD_DIR}" "${SIM_BUILD_DIR}"

# shellcheck source=tools/host-cc.sh
. "${ROOT}/tools/host-cc.sh"

host_cc_check_scripts \
    "${ROOT}/tools/host-cc.sh" \
    "${ROOT}/tools/run-lock_event_window_node.sh" \
    "${ROOT}/tools/run-lock_event_window_c.sh" \
    "${ROOT}/tools/run-sim-event-replay.sh"

if ! command -v node >/dev/null 2>&1; then
    echo "[event-window][Node] 未找到 node。请在本机 Node 环境运行本脚本；" >&2
    echo "[event-window][Node] 仅跑 C 单测请用 bash tools/run-lock_event_window_c.sh。" >&2
    exit 127
fi

if [ "$(host_cc_mode)" = "none" ]; then
    echo "[event-window][Node] 未找到 C 编译器；请安装 WSL Ubuntu gcc，或设置 CC=<gcc|cc|clang>。" >&2
    exit 2
fi

# 1) 真实 C 事件窗口单测 + lock_event_window_fixture（自动跨环境构建）
echo "[event-window][Node] 构建 C 事件窗口单测与 fixture ..."
bash "${ROOT}/tools/run-lock_event_window_c.sh"

# 2) 真实整机事件源 fixture（sim_event_source）
echo "[event-window][Node] 构建真实整机事件源 fixture ..."
bash "${ROOT}/tools/run-sim-event-replay.sh" --build

# 定位产物：本地 Windows gcc 产物带 .exe，WSL/Linux 产物无后缀，二者都尝试。
find_bin() {
    local base="$1" c
    for c in "${base}" "${base}.exe"; do
        if [ -f "${c}" ]; then printf '%s' "${c}"; return 0; fi
    done
    return 1
}
FIX_EVENT="$(find_bin "${BUILD_DIR}/lock_event_window_fixture")" || {
    echo "[event-window][Node] 缺少 lock_event_window_fixture 产物" >&2; exit 2; }
FIX_SIM="$(find_bin "${SIM_BUILD_DIR}/sim_event_source")" || {
    echo "[event-window][Node] 缺少 sim_event_source 产物" >&2; exit 2; }

# Node(Windows) 的 fs/child_process 需要原生 Windows 路径；git-bash 下用 cygpath 转换。
win_path() {
    local p="$1"
    if command -v cygpath >/dev/null 2>&1; then cygpath -w "${p}"; else printf '%s' "${p}"; fi
}
export LOCK_EVENT_FIXTURE="$(win_path "${FIX_EVENT}")"
export SIM_EVENT_FIXTURE="$(win_path "${FIX_SIM}")"

MODE="$(host_cc_mode)"
if [ "${MODE}" = "wsl" ]; then
    export SIM_VIA_WSL=1
    export SIM_WSL_DISTRO="$(host_cc_wsl_distro)"
    echo "[event-window][Node] 跨环境：C fixture 为 WSL Linux ELF，经 wsl 运行。"
else
    unset SIM_VIA_WSL || true
    echo "[event-window][Node] 本机同平台编译：C fixture 直接运行。"
fi

echo "[event-window][Node] LOCK_EVENT_FIXTURE=${LOCK_EVENT_FIXTURE}"
echo "[event-window][Node] SIM_EVENT_FIXTURE=${SIM_EVENT_FIXTURE}"
echo "[event-window][Node] node $(node --version)"

node --check "${ROOT}/server/src/sim-sync.js"

TAP_OUT="${BUILD_DIR}/event_window_node.tap"
NODE_PRELOAD=()
if [ "${MODE}" = "wsl" ]; then
    NODE_PRELOAD=(--require "${ROOT}/tools/sim-wsl-spawn-preload.cjs")
fi

set +e
node "${NODE_PRELOAD[@]}" --test \
    "${ROOT}/server/test/sim-sync.test.js" \
    "${ROOT}/server/test/sim-sync-c-bridge.test.js" \
    "${ROOT}/server/test/sim-sync-sim-source.test.js" | tee "${TAP_OUT}"
NODE_RC=${PIPESTATUS[0]}
set -e

if [ "${NODE_RC}" -ne 0 ] || ! grep -q '^# skipped 0' "${TAP_OUT}" || ! grep -q '^# fail 0' "${TAP_OUT}"; then
    echo "[event-window][Node] 失败：存在失败或跳过用例（C→Node 用例不允许跳过）。" >&2
    grep -E '^# (tests|pass|fail|skipped|todo)' "${TAP_OUT}" >&2 || true
    exit 1
fi

echo "[event-window][Node] Node 适配与真实 C→Node→TCP 联调测试全部通过（跳过 0）"
