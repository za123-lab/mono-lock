#!/usr/bin/env bash
# net_esp_sta 主机单测（纯 C，真实 esp_at.c + 新增 net_esp_sta.c）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/sim"
mkdir -p "${BUILD_DIR}"

CC_BIN="${CC:-}"
if [ -z "${CC_BIN}" ]; then
    for cand in gcc cc clang \
        "/d/Qt/Tools/mingw1120_64/bin/gcc.exe" \
        "/d/Program Files/RedPanda-Cpp/mingw64/bin/gcc.exe" \
        "/d/Program Files (x86)/Dev-Cpp/MinGW64/bin/gcc.exe"; do
        if command -v "${cand}" >/dev/null 2>&1 || [ -x "${cand}" ]; then
            CC_BIN="${cand}"
            break
        fi
    done
fi
if [ -z "${CC_BIN}" ]; then
    echo "[net-esp-sta] no host C compiler found (set CC=...)" >&2
    exit 2
fi

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*) EXE_SUFFIX=".exe" ;;
    *) EXE_SUFFIX="" ;;
esac
BIN="${BUILD_DIR}/test_net_esp_sta${EXE_SUFFIX}"

"${CC_BIN}" -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/drivers/esp_at.c" \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/src/app/net_esp_sta.c" \
    "${ROOT}/firmware/test/host/test_net_esp_sta.c" \
    -o "${BIN}"
"${BIN}"
