#!/usr/bin/env bash
# lock_access 主机单元测试构建/运行器（主机侧，WSL Ubuntu gcc）。
#
# 编译真实模块 firmware/src/app/lock_access.c（-DLOCK_ACCESS_HOST_TEST 启用实现）与
# 主机存储适配器 firmware/test/host/sim_store.c，跑 A1~A4、联合验收整改回归，
# 并用两个独立进程（--write/--read）验证完整临时码策略跨进程恢复。
# 用法（在仓库根目录）：bash tools/run-lock_access.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}" "${BUILD_DIR}/restart"

CC="${CC:-gcc}"
CFLAGS=(
    -std=c11 -Wall -Wextra -Werror
    -DLOCK_ACCESS_HOST_TEST
    -I"${ROOT}/firmware/include"
    -I"${ROOT}/firmware/test/host"
)

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac

BIN="${BUILD_DIR}/test_lock_access${EXE_SUFFIX}"
echo "[lock_access] compiler: $(${CC} --version | head -1)"

"${CC}" "${CFLAGS[@]}" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/test/host/sim_store.c" \
    "${ROOT}/firmware/test/host/test_lock_access.c" \
    -o "${BIN}"

echo "[lock_access] == 主测试套件 =="
"${BIN}" "${BUILD_DIR}"

echo "[lock_access] == 独立进程重启（写阶段）=="
"${BIN}" --write "${BUILD_DIR}/restart"
echo "[lock_access] == 独立进程重启（读阶段）=="
"${BIN}" --read "${BUILD_DIR}/restart"

echo "[lock_access] all lock_access tests passed"
