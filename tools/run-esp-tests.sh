#!/usr/bin/env bash
# ESP-01 WiFi 独立主机测试入口（WSL Ubuntu gcc）。
# 用法（仓库根）：bash tools/run-esp-tests.sh   或   wsl -e bash tools/run-esp-tests.sh
# 只编译驱动核 esp_at 与应用层 m2_esp（经 esp_stub 隔离 HAL/RTOS），不依赖真实硬件。
set -euo pipefail
cd "$(dirname "$0")/.."
out=firmware/build/native
mkdir -p "$out"
flags=(-std=c11 -Wall -Wextra -Werror -Ifirmware/include)
core=(firmware/src/drivers/esp_at.c firmware/src/app/lock_deadline.c)

gcc "${flags[@]}" "${core[@]}" firmware/test/host/test_esp_at.c -o "$out/test_esp_at"
# 应用层：esp_stub 必须置于正式 include 之前。
gcc -Ifirmware/test/host/esp_stub "${flags[@]}" -DM2_ESP "${core[@]}" \
  firmware/src/app/m2_esp.c firmware/test/host/test_m2_esp.c -o "$out/test_m2_esp"

rc=0
echo "[esp] run test_esp_at"
"$out/test_esp_at" || rc=1
echo "[esp] run test_m2_esp"
"$out/test_m2_esp" || rc=1
exit "$rc"