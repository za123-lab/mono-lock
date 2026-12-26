#!/usr/bin/env bash
# 四模块真实实现联合编译/冒烟（非内存替身）。
# 直接链接当前仓库的 02 lock_access.c、03 lock_pin_policy.c、04 lock_alert.c、
# 05 lock_event_window.c 与依赖 lock_deadline.c（不再依赖相邻 ../a..d 工作树）。
# 验证四组真实实现可一起编译、链接、运行（docs/27 §8）。
#
# 用法（在仓库根目录或任意目录）：
#   bash tools/run-lock-joint.sh
#   CC=clang bash tools/run-lock-joint.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"   # 本仓库根

CC="${CC:-gcc}"
CFLAGS=(
    -std=c11 -Wall -Wextra -Werror
    -DLOCK_ACCESS_HOST_TEST -DLOCK_PIN_POLICY_HOST_TEST -DLOCK_ALERT_HOST_TEST -DLOCK_EVENT_WINDOW_HOST_TEST
    -I"$ROOT/firmware/include"
)

BUILD="$ROOT/firmware/build/joint"
mkdir -p "$BUILD"

EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac
BIN="$BUILD/lock_joint${EXE_SUFFIX}"

SRC=(
    "$ROOT/firmware/src/app/lock_access.c"
    "$ROOT/firmware/src/app/lock_pin_policy.c"
    "$ROOT/firmware/src/app/lock_alert.c"
    "$ROOT/firmware/src/app/lock_event_window.c"
    "$ROOT/firmware/src/app/lock_deadline.c"
    "$ROOT/firmware/test/host/test_lock_joint.c"
)

echo "[joint] compiler: $(${CC} --version | head -1)"
"${CC}" "${CFLAGS[@]}" "${SRC[@]}" -o "${BIN}"
echo "[joint] built ${BIN}"
"${BIN}"
