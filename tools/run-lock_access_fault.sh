#!/usr/bin/env bash
# lock_access 存储帧完整性 + 故障注入 主机单元测试构建/运行器（主机侧，WSL Ubuntu gcc）。
#
# 编译真实模块 firmware/src/app/lock_access.c（-DLOCK_ACCESS_HOST_TEST）、
# 介质无关存储帧层 firmware/test/host/lock_store_frame.c 与故障注入套件
# firmware/test/host/test_lock_access_fault.c，验证创建/绑卡/绑指纹/撤销/防窥/
# 临时码余量/重启/写失败/介质损坏下：正常恢复、写失败一致、损坏不静默装载默认权限、
# 越界拒绝。真实 W25Q128 隔离区接入与断电实测由 01/H1 核实布局后完成（见 docs/32）。
# 用法（在仓库根目录）：bash tools/run-lock_access_fault.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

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

BIN="${BUILD_DIR}/test_lock_access_fault${EXE_SUFFIX}"
echo "[lock_access_fault] compiler: $(${CC} --version | head -1)"

"${CC}" "${CFLAGS[@]}" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/test/host/lock_store_frame.c" \
    "${ROOT}/firmware/test/host/test_lock_access_fault.c" \
    -o "${BIN}"

"${BIN}"
echo "[lock_access_fault] all checks passed"