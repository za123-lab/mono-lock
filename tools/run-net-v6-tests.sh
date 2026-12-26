#!/usr/bin/env bash
# v0.4.0 板端联网新增代码主机验证：
#   1) net_time / net_board 主机单测（纯 C）
#   2) net_host_client：net_tls + net_board + net_auth + vendored Mbed TLS 3.6.8 最小配置
#      （真实 TLS 1.3 双向认证链路，供 server/test/net-board-tls.test.js 驱动）
# 不重复已有管理链路测试（v6-host-e2e / v6-host-sync）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${ROOT}/firmware/build/sim"
MB_DIR="${BUILD_DIR}/mb"
mkdir -p "${BUILD_DIR}" "${MB_DIR}"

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
    echo "[net-v6] no host C compiler found (set CC=...)" >&2
    exit 2
fi

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*) EXE_SUFFIX=".exe"; PLAT_LIBS="-lws2_32 -ladvapi32" ;;
    *) EXE_SUFFIX=""; PLAT_LIBS="" ;;
esac

MB_INC=(
    -I"${ROOT}/firmware/include"
    -I"${ROOT}/firmware/third_party/mbedtls/include"
    -DMBEDTLS_CONFIG_FILE='"net_mbedtls_config.h"'
)

echo "[net-v6] building unit tests..."
"${CC_BIN}" -std=c11 -Wall -Wextra -Werror -O1 -DNET_HOST_TEST \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/app/net_time.c" \
    "${ROOT}/firmware/test/host/test_net_time.c" \
    -o "${BUILD_DIR}/test_net_time${EXE_SUFFIX}"
"${CC_BIN}" -std=c11 -Wall -Wextra -Werror -O1 -DNET_HOST_TEST \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/app/net_board.c" \
    "${ROOT}/firmware/test/host/test_net_board.c" \
    -o "${BUILD_DIR}/test_net_board${EXE_SUFFIX}"
"${BUILD_DIR}/test_net_time${EXE_SUFFIX}"
"${BUILD_DIR}/test_net_board${EXE_SUFFIX}"

echo "[net-v6] building Mbed TLS 3.6.8 subset (host)..."
for f in "${ROOT}"/firmware/third_party/mbedtls/library/*.c; do
    b="$(basename "${f}" .c)"
    if [ ! -f "${MB_DIR}/${b}.o" ] || [ "${f}" -nt "${MB_DIR}/${b}.o" ]; then
        "${CC_BIN}" -std=c11 -O1 -DNET_MBEDTLS_BUILD "${MB_INC[@]}" -c "${f}" -o "${MB_DIR}/${b}.o"
    fi
done

echo "[net-v6] building net_host_client..."
CLIENT_SRC=(
    "${ROOT}/firmware/src/app/net_tls.c"
    "${ROOT}/firmware/src/app/net_board.c"
    "${ROOT}/firmware/src/app/net_auth.c"
    "${ROOT}/firmware/test/host/net_host_client.c"
)
"${CC_BIN}" -std=c11 -Wall -Wextra -O1 -DNET_HOST_TEST "${MB_INC[@]}" \
    "${CLIENT_SRC[@]}" "${MB_DIR}"/*.o \
    -o "${BUILD_DIR}/net_host_client${EXE_SUFFIX}" ${PLAT_LIBS}
echo "[net-v6] client: ${BUILD_DIR}/net_host_client${EXE_SUFFIX}"

if [ "${1:---all}" != "--build-only" ] && command -v node >/dev/null 2>&1; then
    echo "[net-v6] running server/test/net-board-tls.test.js..."
    (cd "${ROOT}" && node --test server/test/net-board-tls.test.js)
fi
