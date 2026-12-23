#!/usr/bin/env bash
# 主机侧纯 C 单元测试运行器（native / WSL Ubuntu gcc）。
# 只编译 firmware/src/app 下的纯 C 逻辑与其测试，不依赖 HAL 或 RTOS。
# 用法（在仓库根目录）：bash tools/run-native-tests.sh
# Windows 用 WSL：wsl -e bash -lc 'bash tools/run-native-tests.sh'
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/native"
mkdir -p "${BUILD_DIR}"

CC="${CC:-gcc}"
CFLAGS=(-std=c11 -Wall -Wextra -Werror -I"${ROOT}/firmware/include")

echo "[native] compiler: $(${CC} --version | head -1)"

run_case() {
    local name="$1"; shift
    "${CC}" "${CFLAGS[@]}" "$@" -o "${BUILD_DIR}/${name}"
    "${BUILD_DIR}/${name}"
}

# lock_deadline：截止判断/回绕/毫秒->tick
run_case test_lock_deadline \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/test/host/test_lock_deadline.c"

# lock_wait：等待剩余时间（跨截止、回绕、clamp）
run_case test_lock_wait \
    "${ROOT}/firmware/src/app/lock_wait.c" \
    "${ROOT}/firmware/test/host/test_lock_wait.c"

echo "[native] all host tests passed"