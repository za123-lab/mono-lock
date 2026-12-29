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

# Windows/MSYS 下 MinGW gcc 生成带 .exe 后缀的可执行文件；WSL/Ubuntu 下为空。
EXE_SUFFIX=""
case "${OSTYPE:-}" in
    msys*|cygwin*|win32*) EXE_SUFFIX=".exe" ;;
esac

echo "[native] compiler: $(${CC} --version | head -1)"

run_case() {
    local name="$1"; shift
    "${CC}" "${CFLAGS[@]}" "$@" -o "${BUILD_DIR}/${name}${EXE_SUFFIX}"
    "${BUILD_DIR}/${name}${EXE_SUFFIX}"
}

# lock_deadline：截止判断/回绕/毫秒->tick
run_case test_lock_deadline \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/test/host/test_lock_deadline.c"

# lock_wait：等待剩余时间（跨截止、回绕、clamp）
run_case test_lock_wait \
    "${ROOT}/firmware/src/app/lock_wait.c" \
    "${ROOT}/firmware/test/host/test_lock_wait.c"

# P0 集成认证：统一认证/开锁状态机（5s 回锁/2s 拒绝/连续 5 次 60s 锁定/重复不续期）
run_case test_lock_auth \
    -DLOCK_AUTH_HOST_TEST \
    "${ROOT}/firmware/src/app/lock_auth.c" \
    "${ROOT}/firmware/test/host/test_lock_auth.c"

# P0 集成认证：本地凭据比对（演示配置 / 运行时凭据表注入 / 未登记或非 4 字节拒绝）
run_case test_lock_cred \
    -DLOCK_CRED_HOST_TEST \
    "${ROOT}/firmware/src/app/lock_cred.c" \
    "${ROOT}/firmware/src/app/lock_demo_config.c" \
    "${ROOT}/firmware/test/host/test_lock_cred.c"

# beep_timer：截止值为零/回绕/普通到期/重设/清除（含旧哨兵逻辑的对照）
run_case test_beep_timer \
    "${ROOT}/firmware/src/app/beep_timer.c" \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/test/host/test_beep_timer.c"

# fw_heartbeat：21 字段文本心跳的格式/截断/空指针/最坏长度
run_case test_fw_heartbeat \
    "${ROOT}/firmware/src/app/fw_heartbeat.c" \
    "${ROOT}/firmware/test/host/test_fw_heartbeat.c"

run_case test_uart_rx_account \
    "${ROOT}/firmware/src/app/uart_rx_account.c" \
    "${ROOT}/firmware/test/host/test_uart_rx_account.c"

run_case test_uart_wake_latency \
    "${ROOT}/firmware/src/app/uart_wake_latency.c" \
    "${ROOT}/firmware/test/host/test_uart_wake_latency.c"

# M1 板载存储与时钟纯 C 模块：AT24C02 / W25Q128 驱动核与 UTC 日历换算
run_case test_rtc_time \
    "${ROOT}/firmware/src/app/rtc_time.c" \
    "${ROOT}/firmware/test/host/test_rtc_time.c"

run_case test_at24c02 \
    "${ROOT}/firmware/src/drivers/at24c02.c" \
    "${ROOT}/firmware/test/host/test_at24c02.c"

run_case test_w25q128 \
    "${ROOT}/firmware/src/drivers/w25q128.c" \
    "${ROOT}/firmware/test/host/test_w25q128.c"

run_case test_m1_report \
    "${ROOT}/firmware/src/app/m1_report.c" \
    "${ROOT}/firmware/test/host/test_m1_report.c"

# M1 写测报告行 "W ..." 格式化（含自检观测全局定义，默认未定义 M1_SELFTEST 不编探测/写代码）
run_case test_m1_wtest \
    "${ROOT}/firmware/src/app/m1_selftest.c" \
    "${ROOT}/firmware/test/host/test_m1_wtest.c"

# M2 外设开发（一）：矩阵键盘物理层（消抖/鬼键锁出）与按键输入状态机（PIN/退格/取消/超时）
run_case test_keypad_matrix \
    "${ROOT}/firmware/src/app/keypad_matrix.c" \
    "${ROOT}/firmware/test/host/test_keypad_matrix.c"

run_case test_key_input \
    "${ROOT}/firmware/src/app/key_input.c" \
    "${ROOT}/firmware/test/host/test_key_input.c"

# M2 键盘验证报告行 "K ..." 格式化
run_case test_keypad_report \
    "${ROOT}/firmware/src/app/keypad_report.c" \
    "${ROOT}/firmware/test/host/test_keypad_report.c"

# M2 霍尔门磁 DOUT 状态机：首次去抖、毛刺/抖动、候选重启、丢样、uint32 回绕
run_case test_hall_sensor \
    "${ROOT}/firmware/src/app/hall_sensor.c" \
    "${ROOT}/firmware/test/host/test_hall_sensor.c"

# M2 霍尔验证报告行 "H ..." 格式化（十进制/最坏长度/截断/NULL）
run_case test_hall_report \
    "${ROOT}/firmware/src/app/hall_report.c" \
    "${ROOT}/firmware/test/host/test_hall_report.c"

# M2 RGB 状态灯逻辑（状态→颜色/闪烁/ERROR）与报告行格式化
run_case test_rgb_indicator \
    "${ROOT}/firmware/src/app/rgb_indicator.c" \
    "${ROOT}/firmware/test/host/test_rgb_indicator.c"

run_case test_rgb_report \
    "${ROOT}/firmware/src/app/rgb_report.c" \
    "${ROOT}/firmware/test/host/test_rgb_report.c"

# M2/VO1 TTS 固定提示目录与 GBK 载荷结构校验（首向量 B4 F3 BC D2 BA C3；空串/超长/残缺拒收）
run_case test_tts_catalog \
    "${ROOT}/firmware/src/app/tts_catalog.c" \
    "${ROOT}/firmware/test/host/test_tts_catalog.c"

# VO1 TTS 播报队列（满队/合并/过期/锁定优先/淘汰/覆盖/回绕/峰值）
run_case test_tts_queue \
    "${ROOT}/firmware/src/app/tts_queue.c" \
    "${ROOT}/firmware/test/host/test_tts_queue.c"

# M2/FW1 FPM10A 指纹协议核（组帧向量/流式收包/校验与长度错误/响应解析/索引表）
run_case test_fpm10a \
    "${ROOT}/firmware/src/drivers/fpm10a.c" \
    "${ROOT}/firmware/test/host/test_fpm10a.c"

# M2/FW1 指纹状态机（docs/22 F01~F07 回归）：测试替身目录（fp_stub）必须置于正式 include 之前。
(
    CFLAGS=(-I"${ROOT}/firmware/test/host/fp_stub" "${CFLAGS[@]}")
    run_case test_m2_finger \
        -DM2_FINGER \
        -I"${ROOT}/firmware/src/app" \
        "${ROOT}/firmware/test/host/test_m2_finger.c" \
        "${ROOT}/firmware/src/app/m2_finger.c" \
        "${ROOT}/firmware/src/drivers/fpm10a.c"
)

# ESP-01 WiFi：esp_at 驱动核（分帧/URC/命令事务）与 m2_esp 应用回声状态机（W01~W07 回归）。
run_case test_esp_at \
    "${ROOT}/firmware/src/drivers/esp_at.c" \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/test/host/test_esp_at.c"

# M2_ESP 应用层：测试替身目录（esp_stub）必须置于正式 include 之前，链接真实 m2_esp.c。
(
    CFLAGS=(-I"${ROOT}/firmware/test/host/esp_stub" "${CFLAGS[@]}")
    run_case test_m2_esp \
        -DM2_ESP \
        "${ROOT}/firmware/test/host/test_m2_esp.c" \
        "${ROOT}/firmware/src/app/m2_esp.c" \
        "${ROOT}/firmware/src/drivers/esp_at.c" \
        "${ROOT}/firmware/src/app/lock_deadline.c"
)

# 01 RTOS 管理共享接线：替身 FreeRTOS 队列 + 替身 lock_integ 管理 API，验证会话守卫/串行投递/异步终态/错误映射
echo "[native] running rtos_admin link tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -DLOCK_INTEG \
    -I"${ROOT}/firmware/test/host/rtos_admin_stub" \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/rtos/rtos_admin.c" \
    "${ROOT}/firmware/test/host/test_rtos_admin.c" \
    -o "${BUILD_DIR}/test_rtos_admin${EXE_SUFFIX}"
"${BUILD_DIR}/test_rtos_admin${EXE_SUFFIX}"

# 整机指纹轮询：真实协议解析器 + 模拟 USART2
run_case test_fp_auth -DLOCK_INTEG \
    "${ROOT}/firmware/src/drivers/fpm10a.c" \
    "${ROOT}/firmware/src/app/fp_auth.c" \
    "${ROOT}/firmware/test/host/test_fp_auth.c"

# 指纹管理双采录入：带延迟应答模拟，验证 GenImg 重试跨过首次等待窗后仍正常推进（deadline 刷新回归）
run_case test_fp_auth_admin -DLOCK_INTEG \
    "${ROOT}/firmware/src/drivers/fpm10a.c" \
    "${ROOT}/firmware/src/app/fp_auth.c" \
    "${ROOT}/firmware/test/host/test_fp_auth_admin.c"

# 公共接口契约(lock_iface.h)：02~05 调用顺序最小可编译示例（内存替身，非业务实现）
run_case test_lock_iface \
    "${ROOT}/firmware/test/host/test_lock_iface.c"

# 管理员改密：lock_access 摘要字段序列化/反序列化/旧快照兼容
echo "[native] running lock_access admin cred tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -Wno-unused-function -DLOCK_ACCESS_HOST_TEST \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/test/host/test_lock_access_admin_cred.c" \
    -o "${BUILD_DIR}/test_lock_access_admin_cred${EXE_SUFFIX}"
"${BUILD_DIR}/test_lock_access_admin_cred${EXE_SUFFIX}"

# 管理员改密：net_board 口令策略（15~64 码点，禁纯空白/控制符/无效 UTF-8）白盒单测
echo "[native] running net_board SETAPW policy tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -Wno-unused-function -DLOCK_INTEG \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/test/host/test_net_board_setapw.c" \
    -o "${BUILD_DIR}/test_net_board_setapw${EXE_SUFFIX}"
"${BUILD_DIR}/test_net_board_setapw${EXE_SUFFIX}"

# 门久开 ALERT 事件编码（active/recovered/refId/不可信 ts/非法 status 拒绝；真实 C 编码）
echo "[native] running net_board ALERT encode tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -Wno-unused-function -DLOCK_INTEG \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/test/host/test_net_board_alert.c" \
    -o "${BUILD_DIR}/test_net_board_alert${EXE_SUFFIX}"
"${BUILD_DIR}/test_net_board_alert${EXE_SUFFIX}"

# M2 RFID：MFRC522 驱动核（假 SPI 模型）、卡在场状态机、报告行格式化
run_case test_rc522 \
    "${ROOT}/firmware/src/drivers/rc522.c" \
    "${ROOT}/firmware/test/host/test_rc522.c"

run_case test_rfid_card \
    "${ROOT}/firmware/src/app/rfid_card.c" \
    "${ROOT}/firmware/test/host/test_rfid_card.c"

run_case test_rfid_report \
    "${ROOT}/firmware/src/app/rfid_report.c" \
    "${ROOT}/firmware/test/host/test_rfid_report.c"

# 05 离线事件窗口 C 单测与 C fixture（供 C→Node→TCP 联调复用）
echo "[native] running lock_event_window C unit tests ..."
bash "${ROOT}/tools/run-lock_event_window_c.sh"

# 05 事件编号高水位持久化 + 缺口检测（P0-2/P1-3）
echo "[native] running lock_event_persist C unit tests ..."
bash "${ROOT}/tools/run-lock_event_persist.sh"

# 四模块真实实现联合冒烟（02/03/04/05，不依赖相邻工作树）
echo "[native] running 4-module joint smoke ..."
bash "${ROOT}/tools/run-lock-joint.sh"

"${CC}" "${CFLAGS[@]}" -DLOCK_INTEG "${ROOT}/firmware/test/host/test_event_log.c" \
  "${ROOT}/firmware/src/app/lock_event_log.c" "${ROOT}/firmware/src/app/lock_event_window.c" \
  "${ROOT}/firmware/src/app/lock_store_frame.c" -o "${BUILD_DIR}/test_event_log${EXE_SUFFIX}"
"${BUILD_DIR}/test_event_log${EXE_SUFFIX}"

echo "[native] all host tests passed"
# P0 固件命令行模拟器 SIM-1：真实 lock_integ 编排 + BSP 替身，跑 S1~S9 回归。
echo "[native] running SIM-1 lock simulator (S1~S10) ..."
bash "${ROOT}/tools/run-lock-sim.sh" --test
# 01 C 板端管理 TEMPPW/MODE（op8..14）真实 lock_integ 端到端（SIM 内存 store 替身，只读 #include lock_integ.c）
echo "[native] running lock_integ TEMPPW/MODE admin tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -DLOCK_INTEG \
    -I"${ROOT}/firmware/test/sim/stub" \
    -I"${ROOT}/firmware/test/sim" \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/app/lock_auth.c" \
    "${ROOT}/firmware/src/app/lock_cred.c" \
    "${ROOT}/firmware/src/app/lock_demo_config.c" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/src/app/lock_pin_policy.c" \
    "${ROOT}/firmware/src/app/lock_pin_bridge.c" \
    "${ROOT}/firmware/src/app/lock_alert.c" \
    "${ROOT}/firmware/src/app/lock_alert_port.c" \
    "${ROOT}/firmware/src/app/rtc_time.c" \
    "${ROOT}/firmware/src/app/lock_event_window.c" \
    "${ROOT}/firmware/src/app/key_input.c" \
    "${ROOT}/firmware/src/app/keypad_matrix.c" \
    "${ROOT}/firmware/src/app/rfid_card.c" \
    "${ROOT}/firmware/src/app/hall_sensor.c" \
    "${ROOT}/firmware/src/app/rgb_indicator.c" \
    "${ROOT}/firmware/src/app/beep_timer.c" \
    "${ROOT}/firmware/src/app/tts_catalog.c" \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/test/sim/sim_core.c" \
    "${ROOT}/firmware/test/host/test_lock_integ_temp_admin.c" \
    -o "${BUILD_DIR}/test_lock_integ_temp_admin${EXE_SUFFIX}"
"${BUILD_DIR}/test_lock_integ_temp_admin${EXE_SUFFIX}"
# 认证事件发生时间接入可信时钟（未知/可信/撤销，PIN 与刷卡路径）
echo "[native] running lock_integ event time tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -DLOCK_INTEG \
    -I"${ROOT}/firmware/test/sim/stub" \
    -I"${ROOT}/firmware/test/sim" \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/app/lock_auth.c" \
    "${ROOT}/firmware/src/app/lock_cred.c" \
    "${ROOT}/firmware/src/app/lock_demo_config.c" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/src/app/lock_pin_policy.c" \
    "${ROOT}/firmware/src/app/lock_pin_bridge.c" \
    "${ROOT}/firmware/src/app/lock_alert.c" \
    "${ROOT}/firmware/src/app/lock_alert_port.c" \
    "${ROOT}/firmware/src/app/rtc_time.c" \
    "${ROOT}/firmware/src/app/lock_event_window.c" \
    "${ROOT}/firmware/src/app/key_input.c" \
    "${ROOT}/firmware/src/app/keypad_matrix.c" \
    "${ROOT}/firmware/src/app/rfid_card.c" \
    "${ROOT}/firmware/src/app/hall_sensor.c" \
    "${ROOT}/firmware/src/app/rgb_indicator.c" \
    "${ROOT}/firmware/src/app/beep_timer.c" \
    "${ROOT}/firmware/src/app/tts_catalog.c" \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/test/sim/sim_core.c" \
    "${ROOT}/firmware/test/host/test_lock_integ_event_time.c" \
    -o "${BUILD_DIR}/test_lock_integ_event_time${EXE_SUFFIX}"
"${BUILD_DIR}/test_lock_integ_event_time${EXE_SUFFIX}"

# v0.6.0 人员管理：数据层（lock_access）接口/边界/持久化/故障保护主机测试
echo "[native] running people management (lock_access) tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -DLOCK_ACCESS_HOST_TEST \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/test/host/test_people_access.c" \
    -o "${BUILD_DIR}/test_people_access${EXE_SUFFIX}"
"${BUILD_DIR}/test_people_access${EXE_SUFFIX}"

# v0.6.0 人员管理：net_board USER/CARDBIND/FPBIND/PINBIND 协议层白盒测试
echo "[native] running people management (net_board protocol) tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -Wno-unused-function -DLOCK_INTEG \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/test/host/test_net_board_people.c" \
    -o "${BUILD_DIR}/test_net_board_people${EXE_SUFFIX}"
"${BUILD_DIR}/test_net_board_people${EXE_SUFFIX}"

# v0.6.0 人员管理：真实 lock_integ 端到端（SIM 内存 store 替身，认证拒绝/重启恢复/写失败回滚）
echo "[native] running people management (lock_integ) integration tests ..."
"${CC}" -std=c11 -Wall -Wextra -Werror -DLOCK_INTEG \
    -I"${ROOT}/firmware/test/sim/stub" \
    -I"${ROOT}/firmware/test/sim" \
    -I"${ROOT}/firmware/include" \
    "${ROOT}/firmware/src/app/lock_auth.c" \
    "${ROOT}/firmware/src/app/lock_cred.c" \
    "${ROOT}/firmware/src/app/lock_demo_config.c" \
    "${ROOT}/firmware/src/app/lock_access.c" \
    "${ROOT}/firmware/src/app/lock_pin_policy.c" \
    "${ROOT}/firmware/src/app/lock_pin_bridge.c" \
    "${ROOT}/firmware/src/app/lock_alert.c" \
    "${ROOT}/firmware/src/app/lock_alert_port.c" \
    "${ROOT}/firmware/src/app/rtc_time.c" \
    "${ROOT}/firmware/src/app/lock_event_window.c" \
    "${ROOT}/firmware/src/app/key_input.c" \
    "${ROOT}/firmware/src/app/keypad_matrix.c" \
    "${ROOT}/firmware/src/app/rfid_card.c" \
    "${ROOT}/firmware/src/app/hall_sensor.c" \
    "${ROOT}/firmware/src/app/rgb_indicator.c" \
    "${ROOT}/firmware/src/app/beep_timer.c" \
    "${ROOT}/firmware/src/app/tts_catalog.c" \
    "${ROOT}/firmware/src/app/lock_deadline.c" \
    "${ROOT}/firmware/test/sim/sim_core.c" \
    "${ROOT}/firmware/test/host/test_people_integ.c" \
    -o "${BUILD_DIR}/test_people_integ${EXE_SUFFIX}"
"${BUILD_DIR}/test_people_integ${EXE_SUFFIX}" > "${BUILD_DIR}/test_people_integ.log" 2>&1 || { tail -60 "${BUILD_DIR}/test_people_integ.log"; exit 1; }
grep -E "test_people_integ:" "${BUILD_DIR}/test_people_integ.log"

# v0.5.0 P1 手机配网：wifi_setup_at/http/store/page/主状态机 主机测试
echo "[native] running wifi-setup host tests ..."
bash "${ROOT}/tools/run-wifi-setup-tests.sh"

# v0.5.0 P1 配网后 STA 恢复：net_esp_sta“ESP 自身凭据模式”（use_esp_cred=1）
echo "[native] running net_esp_sta ESP-credential host tests ..."
bash "${ROOT}/tools/run-net-esp-cred-test.sh"
