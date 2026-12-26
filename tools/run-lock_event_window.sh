#!/usr/bin/env bash
# 05 离线事件窗口与补传适配测试总入口（docs/27 §6 D1~D4、§8）。
#
# 已拆分：C 步骤与 Node 步骤各自可独立运行：
#   - bash tools/run-lock_event_window_c.sh      仅 gcc/CC 编译并跑 C 单测（WSL 可用）
#   - bash tools/run-lock_event_window_node.sh   仅 Node 适配 + 真实 C→Node→TCP 联调
#
# 本脚本兼容旧一键用法：
#   bash tools/run-lock_event_window.sh
#   wsl -d Ubuntu-24.04 -- bash tools/run-lock_event_window.sh
# 规则：C 步骤必须通过；检测到 node 才执行 Node 步骤；WSL 无 node 时明确提示跳过
# Node 步骤并以 0 退出（C 单测结果独立有效），不再让整套测试中途失败。
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

echo "[event-window] (1/2) C 主机单测（gcc/CC）"
bash "${ROOT}/tools/run-lock_event_window_c.sh"
C_RC=$?
if [ "${C_RC}" -ne 0 ]; then
    echo "[event-window] C 步骤失败 exit=${C_RC}" >&2
    exit "${C_RC}"
fi

if command -v node >/dev/null 2>&1; then
    echo "[event-window] (2/2) Node 协议适配与真实 C→Node→TCP 联调测试"
    bash "${ROOT}/tools/run-lock_event_window_node.sh"
    exit $?
fi

echo "[event-window] 未检测到 node（WSL 环境常见）：C 单测已通过，Node 步骤已跳过。"
echo "[event-window] 请在 Windows 侧执行: bash tools/run-lock_event_window_node.sh"
exit 0
