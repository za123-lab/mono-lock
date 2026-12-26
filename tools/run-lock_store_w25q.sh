#!/usr/bin/env bash
# W25Q128 隔离区存储适配器主机测试构建/运行器（Agent 02 / L2，WSL Ubuntu gcc）。
#
# 编译：真实 lock_access.c（-DLOCK_ACCESS_HOST_TEST）、可上板帧层 src/app/lock_store_frame.c、
# 新增 W25Q128 适配器 lock_store_w25q.c、真实 w25q128 驱动核与假 SPI Flash 测试。
# 验证：保存后重新初始化读回人员/密码/卡/指纹授权；撤销后重载仍拒绝；写失败不报保存成功；
# 未确认分区不访问 Flash；SPI1 锁钩子覆盖所有 Flash 事务。真实板端写入待 H1/01 确认隔离区。
# 用法（仓库根目录）：bash tools/run-lock_store_w25q.sh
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

BIN="${BUILD_DIR}/test_lock_store_w25q${EXE_SUFFIX}"
echo "[lock_store_w25q] compiler: $(${CC} --version | head -1)"

"${CC}" "${CFLAGS[@]}" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/src/drivers/w25q128.c" \
    "${ROOT}/firmware/src/app/lock_store_w25q.c" \
    "${ROOT}/firmware/src/app/lock_store_frame.c" \
    "${ROOT}/firmware/test/host/test_lock_store_w25q.c" \
    -o "${BIN}"

"${BIN}"
echo "[lock_store_w25q] all checks passed"
