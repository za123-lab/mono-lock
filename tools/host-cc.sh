#!/usr/bin/env bash
# 主机 C 工具链统一层（被 run-sim-event-replay.sh / run-lock_event_window_c.sh /
# run-lock_event_window_node.sh / run-lock_event_window.sh 引用）。
#
# 解决的问题（复验报告 §中优先级 + 本组 05 整改）：
#   1. Windows 检出 tools/*.sh 为 CRLF，WSL 直接运行会以 "/bin/bash^M" 失败；
#   2. 主机测试串自建 fixture 分支曾漏 -DLOCK_EVENT_WINDOW_HOST_TEST；
#   3. 同一仓库在不同宿主（WSL / Git Bash / Linux）需要一致的编译器探测、.exe 后缀
#      与 fixture 路径选择，避免 Windows Node 误用 WSL 编译的 ELF（反之亦然）；
#   4. Windows 侧往往没有本机 gcc，只有 WSL Ubuntu 的 gcc，需要明确“就地编译”还是
#      “自举进 WSL 编译”，并统一给 Node 侧说明可执行文件的运行方式。
#
# 约定：
#   - 本文件只定义函数，不做构建动作，可安全重复 source；
#   - 函数名统一 host_cc_* 前缀；
#   - 返回 flags 列表的函数逐行输出，调用方用 mapfile 收集；
#   - 任何函数都不应因“环境缺失”直接退出脚本，只返回非零并打印可读提示。

# ------------------------------------------------------------------
# 换行符自检
# ------------------------------------------------------------------
host_cc_check_eol() {
    local f="${1:-}"
    [ -f "${f}" ] || return 0
    if head -c 4000 "${f}" | grep -q $'\r'; then
        echo "[host-cc] ${f} 含 CRLF 换行；请用 .gitattributes(eol=lf) + git add --renormalize 修正" >&2
        return 1
    fi
    return 0
}

host_cc_check_scripts() {
    local rc=0 f
    for f in "$@"; do
        host_cc_check_eol "${f}" || rc=1
    done
    return "${rc}"
}

# ------------------------------------------------------------------
# 平台判定
# ------------------------------------------------------------------
host_cc_is_windows() {
    case "${OSTYPE:-}" in
        msys*|cygwin*|win32*) return 0 ;;
    esac
    case "$(uname -s 2>/dev/null)" in
        MINGW*|MSYS*|CYGWIN*) return 0 ;;
    esac
    return 1
}

# Windows 本机 gcc 产物才带 .exe；WSL 编译出的 ELF 无后缀也不带。
host_cc_exe_suffix() {
    if host_cc_is_windows; then
        printf '.exe'
    fi
}

# Windows 下把 MSYS 路径转成 Node 可识别的形式；其他平台原样返回。
host_cc_native_path() {
    local p="${1:-}"
    if host_cc_is_windows; then
        local d
        d="$(cd "$(dirname "${p}")" 2>/dev/null && pwd -W 2>/dev/null || true)"
        if [ -n "${d}" ]; then
            printf '%s/%s' "${d}" "$(basename "${p}")"
            return 0
        fi
    fi
    printf '%s' "${p}"
}

# ------------------------------------------------------------------
# 编译器选择：显式 CC 优先，其次 gcc / cc / clang（仅本机）
# ------------------------------------------------------------------
host_cc_pick() {
    if [ -n "${CC:-}" ]; then
        printf '%s' "${CC}"
        return 0
    fi
    local cand
    for cand in gcc cc clang; do
        if command -v "${cand}" >/dev/null 2>&1; then
            printf '%s' "${cand}"
            return 0
        fi
    done
    return 1
}

host_cc_has_local_cc() {
    host_cc_pick >/dev/null 2>&1
}

# ------------------------------------------------------------------
# WSL 回退（Windows 侧无本机 gcc 时，用 WSL Ubuntu gcc 编译 Linux 目标）
# ------------------------------------------------------------------
host_cc_wsl_distro() {
    printf '%s' "${SIM_WSL_DISTRO:-Ubuntu-24.04}"
}

host_cc_wsl_available() {
    host_cc_is_windows || return 1
    command -v wsl >/dev/null 2>&1 || command -v wsl.exe >/dev/null 2>&1
}

host_cc_wsl_has_cc() {
    host_cc_wsl_available || return 1
    local d
    d="$(host_cc_wsl_distro)"
    wsl -d "${d}" -- bash -lc 'command -v gcc >/dev/null 2>&1 || command -v cc >/dev/null 2>&1' >/dev/null 2>&1
}

# 返回编译模式：local（本机 gcc）| wsl（WSL gcc）| none（无可用编译器）。
host_cc_mode() {
    if host_cc_has_local_cc; then
        printf 'local'
        return 0
    fi
    if host_cc_wsl_has_cc; then
        printf 'wsl'
        return 0
    fi
    printf 'none'
    return 1
}

# MSYS 路径（/d/a/b）转 WSL 路径（/mnt/d/a/b）；其他原样返回。
host_cc_msys_to_wsl() {
    local p="${1:-}"
    case "${p}" in
        /[a-zA-Z]/*) printf '/mnt%s' "${p}" ;;
        *) printf '%s' "${p}" ;;
    esac
}

# 若当前在 Windows 且无本机 gcc，但有 WSL gcc：用 WSL 重新执行指定脚本（自举）。
#   参数：<脚本相对仓库根路径> [额外参数...]
#   返回：0 表示已在 WSL 内完成（调用方应停止本地执行）；非零表示应本地继续执行。
# 用法：
#   if host_cc_bootstrap_wsl "$0 相对路径" "$@"; then exit $?; fi
host_cc_bootstrap_wsl() {
    local script="${1:-}"
    shift || true
    [ -n "${script}" ] || return 1
    [ "$(host_cc_mode)" = "wsl" ] || return 1
    local d root_wsl
    d="$(host_cc_wsl_distro)"
    root_wsl="$(host_cc_msys_to_wsl "${ROOT:-$(pwd)}")"
    echo "[host-cc] 本机无 gcc，自举进 WSL(${d}) 编译：${script}" >&2
    wsl -d "${d}" -- bash -lc "cd '${root_wsl}' && bash '${script}' $*"
    return $?
}

# ------------------------------------------------------------------
# 统一编译宏（逐行输出，调用方用 mapfile -t 收集）
# ------------------------------------------------------------------
# 05 事件窗口纯 C 单测 / fixture
host_cc_cflags_event_window() {
    printf '%s\n' \
        -std=c11 -Wall -Wextra -Werror \
        -DLOCK_EVENT_WINDOW_HOST_TEST
}

# 真实 lock_integ + SIM 事件源桥（与 run-lock-sim.sh 同一宏口径）
host_cc_cflags_sim_event_source() {
    printf '%s\n' \
        -std=c11 -Wall -Wextra -Werror \
        -DLOCK_INTEG
}
