#!/usr/bin/env bash
# 手机配网新增模块主机单测汇总（WSL Ubuntu / 主机 gcc，纯 C）。
# 覆盖：wifi_setup_at（AP 多连接 AT）、wifi_setup_store（A/B 存储）、wifi_setup_http（请求/表单）、
#       wifi_setup_page（页面渲染）、wifi_setup（主状态机 + KEY3 + D1，假 ESP/假手机）。
# 用法（仓库根目录）：bash tools/run-wifi-setup-tests.sh
# Windows 用 WSL：wsl -e bash -lc 'bash tools/run-wifi-setup-tests.sh'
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
    echo "[wifi-setup] no host C compiler found (set CC=...)" >&2
    exit 2
fi

case "$(uname -s 2>/dev/null)" in
    MINGW*|MSYS*|CYGWIN*) EXE_SUFFIX=".exe" ;;
    *) EXE_SUFFIX="" ;;
esac

INC="${ROOT}/firmware/include"
APP="${ROOT}/firmware/src/app"
DRV="${ROOT}/firmware/src/drivers"
TST="${ROOT}/firmware/test/host"
CFLAGS=(-std=c11 -Wall -Wextra -Werror -I"${INC}")

run_case() {
    local name="$1"; shift
    local bin="${BUILD_DIR}/${name}${EXE_SUFFIX}"
    echo "[wifi-setup] building ${name} ..."
    "${CC_BIN}" "${CFLAGS[@]}" "$@" -o "${bin}"
    "${bin}"
}

run_case test_wifi_setup_at \
    "${APP}/wifi_setup_at.c" "${APP}/lock_deadline.c" "${TST}/test_wifi_setup_at.c"

run_case test_wifi_setup_store \
    "${DRV}/at24c02.c" "${APP}/wifi_setup_store.c" "${TST}/test_wifi_setup_store.c"

run_case test_wifi_setup_http \
    "${APP}/wifi_setup_http.c" "${APP}/lock_deadline.c" "${TST}/test_wifi_setup_http.c"

run_case test_wifi_setup_page \
    "${TST}/test_wifi_setup_page.c"

run_case test_wifi_setup \
    "${APP}/wifi_setup.c" "${APP}/wifi_setup_at.c" "${APP}/wifi_setup_http.c" \
    "${APP}/wifi_setup_store.c" "${DRV}/at24c02.c" "${APP}/lock_deadline.c" \
    "${TST}/test_wifi_setup.c"

# v0.5.0 P1 路线 A：网络配置来源纯决策（启动有/无记录、恢复、断电重启读 24C02）
run_case test_net_prov_policy \
    -DNET_PROV_POLICY_HOST_TEST \
    "${DRV}/at24c02.c" "${APP}/wifi_setup_store.c" "${APP}/net_prov_policy.c" \
    "${TST}/test_net_prov_policy.c"

echo "[wifi-setup] all cases passed."