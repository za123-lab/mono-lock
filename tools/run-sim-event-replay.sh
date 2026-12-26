#!/usr/bin/env bash
# 05 事件回放永久回归：真实 lock_integ + SIM 事件源 stdio 桥构建/运行器。
#
# 与 run-lock-sim.sh 的区别：
#   - 入口是 firmware/test/sim/sim_event_source.c（以只读方式 #include lock_integ.c，
#     把真实静态事件窗口 s_evwin 暴露为 syncSnapshot/stat 能力），不是 sim_main.c；
#   - 因此 **不能** 再单独编译 lock_integ.c，否则会重复定义；
#   - 产物是给 server/test/sim-sync-sim-source.test.js 驱动的 fixture。
#
# 跨环境（工具链统一层 tools/host-cc.sh）：
#   - Linux / WSL 内：直接用本机 gcc 编译；
#   - Windows Git Bash 且无本机 gcc：自动自举进 WSL(Ubuntu) 用 gcc 编译 Linux 产物，
#     Windows 侧 Node 经 wsl 运行该产物（run-lock_event_window_node.sh 负责提示）。
#
# 用法（仓库根目录）：
#   bash tools/run-sim-event-replay.sh            # 构建 fixture
#   bash tools/run-sim-event-replay.sh --build    # 同上（显式）
#   bash tools/run-sim-event-replay.sh --selftest # 构建后管道 PING 自测
# 完整验收入口见 tools/run-lock_event_window_node.sh。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/sim"
mkdir -p "${BUILD_DIR}"

# 与 05 其他脚本共用同一套编译器/宏/后缀选择逻辑（tools/host-cc.sh 的 host_cc_* 函数）。
# shellcheck source=tools/host-cc.sh
. "${ROOT}/tools/host-cc.sh"

host_cc_check_scripts "${ROOT}/tools/host-cc.sh" "${ROOT}/tools/run-sim-event-replay.sh"

# 无本机 gcc 时自举进 WSL（若可用）。
if [ "$(host_cc_mode)" = "wsl" ]; then
    host_cc_bootstrap_wsl "tools/run-sim-event-replay.sh" "$@"
    exit $?
fi

MODE="$(host_cc_mode)"
if [ "${MODE}" = "none" ]; then
    echo "[sim-event-source] 未找到 C 编译器；请设置 CC=<gcc|cc|clang>，或安装 WSL Ubuntu gcc。" >&2
    exit 2
fi

HOST_CC="$(host_cc_pick)"
EXE_SUFFIX="$(host_cc_exe_suffix)"
BIN="${BUILD_DIR}/sim_event_source${EXE_SUFFIX}"
mapfile -t SIM_CFLAGS < <(host_cc_cflags_sim_event_source)
SIM_CFLAGS+=(
    -I"${ROOT}/firmware/test/sim/stub"
    -I"${ROOT}/firmware/test/sim"
    -I"${ROOT}/firmware/include"
)

# 源集与 run-lock-sim.sh 一致，唯一差异：用 sim_event_source.c 取代 sim_main.c，
# 并去掉单独编译的 lock_integ.c（它由 sim_event_source.c 直接包含）。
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
    "${ROOT}/firmware/test/sim/sim_event_source.c"
)

echo "[sim-event-source] mode: ${MODE}, compiler: $(${HOST_CC} --version | head -1)"
# 干净构建：先删旧产物，避免残留可执行文件掩盖失败。
rm -f "${BIN}"
"${HOST_CC}" "${SIM_CFLAGS[@]}" "${SRC[@]}" -o "${BIN}"
echo "[sim-event-source] fixture: ${BIN}"

if [ "${1:---build}" = "--selftest" ]; then
    printf 'PING\nQUIT\n' | "${BIN}"
fi
