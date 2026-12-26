#!/usr/bin/env bash
# 四模块真实实现联合编译/冒烟（非内存替身）。
# 链接 02 lock_access.c、03 lock_pin_policy.c、04 lock_alert.c、05 lock_event_window.c + 依赖
# lock_deadline.c；头取自各组工作树(../a..d)，公共聚合头用本工作树 lock_iface.h。
# 验证接口统一后四组真实实现可一起编译、链接、运行（docs/27 §8）。
#
# 前提：a/b/c/d 工作树存在对应暂存实现（02/03/04/05 第一轮验收产物）。
# 用法（在 sim 工作树根）：bash tools/run-lock-joint.sh
# Windows 用 WSL：wsl -d Ubuntu-24.04 -- bash tools/run-lock-joint.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"   # sim 工作树根
WT="$(cd "$ROOT/.." && pwd)"               # _scratch/wt

CC="${CC:-gcc}"
CFLAGS=(
    -std=c11 -Wall -Wextra -Werror
    -DLOCK_ACCESS_HOST_TEST -DLOCK_PIN_POLICY_HOST_TEST -DLOCK_ALERT_HOST_TEST
    -I"$ROOT/firmware/include"
    -I"$WT/a/firmware/include"
    -I"$WT/b/firmware/include"
    -I"$WT/c/firmware/include"
    -I"$WT/d/firmware/include"
)

BUILD="$ROOT/firmware/build/joint"
mkdir -p "$BUILD"
BIN="$BUILD/lock_joint"

SRC=(
    "$WT/a/firmware/src/app/lock_access.c"
    "$WT/b/firmware/src/app/lock_pin_policy.c"
    "$WT/c/firmware/src/app/lock_alert.c"
    "$WT/d/firmware/src/app/lock_event_window.c"
    "$ROOT/firmware/src/app/lock_deadline.c"
    "$ROOT/firmware/test/host/test_lock_joint.c"
)

echo "[joint] compiler: $(${CC} --version | head -1)"
"${CC}" "${CFLAGS[@]}" "${SRC[@]}" -o "${BIN}"
echo "[joint] built ${BIN}"
"${BIN}"
