/*
 * M2/N1 ESP-01 单件验证构建（仅 -ExtraDefines M2_ESP；默认构建不引用、不配置 PB10/PB11）。
 *
 * 作用：Input 任务每 10 ms 调用 m2_esp_loop()，通过 USART1（板载 USB 调试口，115200 8N1）
 * 接收 ASCII 命令行，经 USART3(PB10/PB11, DMA1 循环接收) + esp_at 驱动核与 P7 座 ESP-01 交互。
 *
 * 硬件前置（docs/03 §2/§3、docs/19 §G）：
 *   - 烧录与上电前必须确认 U13（RC522）空座隔离（P7-8 与 U13-2 共用 U14 VDD_WIFI）。
 *   - 确认 UART3 选择排针跳帽 3-5、4-6 就位，P6 无外接。
 *
 * 串口命令（以换行结束，自动忽略 \r）：
 *   help                 打印命令列表
 *   baud <rate>          重设 USART3 波特率（如 115200 / 9600）
 *   at                   测试基础 AT 响应
 *   gmr                  查询 AT/SDK 版本信息
 *   init                 执行标准初始化序列（AT→ATE0→GMR→CWMODE=1→CIPMUX=0→CIPMODE=0→CIPDINFO=0）
 *   join <ssid> <pwd>    连接测试 AP（密码不回显、不入日志，发完即清零）
 *   leave                断开当前 AP（AT+CWQAP）
 *   ip                   查询本机 STA IP（AT+CIFSR）
 *   tcp <host> <port>    建立单连接 TCP（AT+CIPSTART）
 *   close                关闭 TCP（AT+CIPCLOSE）
 *   send <text>          通过显式长度 AT+CIPSEND 发送文本
 *   bin [n]              发送 n 字节含 0x00/0x1E/0x0A/+++/CLOSED/+IPD 的二进制测试包并校验回声（1..1024，默认 256）
 *   raw <cmd>            发送自定义非敏感 AT 命令（禁止 CWJAP）
 *   abort                中止在途 AT 命令
 *   stat                 打印 USART3 DMA 与 esp_at 诊断计数
 */
#ifndef M2_ESP_H
#define M2_ESP_H

#include <stdint.h>

void m2_esp_loop(uint32_t loopn, uint32_t now_ms);

/* J-Link / 诊断可观测全局。 */
extern volatile uint32_t g_m2_esp_init_done;    /* 1=USART3 与 esp_at 已初始化 */
extern volatile uint32_t g_m2_esp_cmds;         /* 控制台已受理命令数 */
extern volatile uint32_t g_m2_esp_bin_pass;     /* 二进制回声自测通过次数 */
extern volatile uint32_t g_m2_esp_bin_fail;     /* 二进制回声自测失败次数 */
extern volatile uint32_t g_m2_esp_last_res;     /* 最近一次 AT 命令结果码（esp_cmd_res_t） */
extern volatile uint32_t g_m2_esp_out_dropped;  /* 诊断输出队列满丢弃行数 */

#endif /* M2_ESP_H */
