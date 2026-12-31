# 门序 MONO · 联网智能门锁系统

门序 MONO 是一套基于 **GEC-M4（STM32F407ZET6）教学台架** 的联网电子锁系统：本地支持键盘密码、指纹、RFID 卡三种认证方式，通过 ESP-01（ESP8266）接入本地 Node.js 网关，提供浏览器管理台、Windows 桌面端与 Android 客户端。全部开锁输出为教学模拟负载，不用于真实门禁。

## 功能概览

- **本地认证**：键盘 PIN、FPM10A 指纹、RC522 RFID；连续失败锁定、防窥密码、统一认证状态机与 5 秒模拟开锁窗口。
- **人员与凭据**：人员名册、单一共享用户密码、访客临时码、卡片/指纹绑定与停用、离线事件掉电恢复（W25Q128）。
- **联网与安全**：ESP-01 透传、TLS 1.3 双向认证、自定义 v6 应用层协议、管理员口令加盐摘要与修改复核。
- **网关与管理**：Node.js 本地网关、WebSocket/HTTP 管理台（门序 MONO）、可选受控局域网 HTTPS/WSS 入口、指纹考勤、告警与考勤导出。
- **双端客户端**：Electron Windows 桌面端与 Android 扫码客户端（均在本仓库内维护）。

## 目录结构

| 目录 | 内容 |
|---|---|
| `firmware/` | STM32F407 固件源码、Keil MDK 工程、主机纯 C 测试、第三方库 |
| `server/` | Node.js 网关服务端（设备 TLS 端口、HTTP/WS、Mock 门锁） |
| `web/` | 零构建静态管理台与固件模拟器页面 |
| `apps/desktop/` | Windows 桌面端（Electron） |
| `apps/android/` | Android 客户端 |
| `tools/` | 构建/烧录/测试脚本与调试工作台 |
| `docs/` | 引脚、协议、安全、凭据、联网、实现说明等技术文档 |

## 快速开始（Mock 演示）

需要 Node.js 20+：

```powershell
cd server
npm ci
npm run check
npm test
$env:MOCK_ADMIN_PASSWORD = [System.Net.NetworkCredential]::new("", (Read-Host "输入本次演示口令，15～64 个字符" -AsSecureString)).Password
try { npm start -- --mock } finally { Remove-Item Env:MOCK_ADMIN_PASSWORD }
```

访问 `http://127.0.0.1:8080`，使用刚设置的演示口令登录。详情见 [服务端说明](server/README.md) 与 [网页说明](web/README.md)。

## 固件构建与主机测试

固件使用 Keil MDK（ARMCC 5）构建，主机纯 C 测试使用 gcc：

```powershell
./tools/build-keil.ps1 -Rebuild -TimeoutSeconds 420 -ExtraDefines LOCK_INTEG
```

```bash
bash tools/run-native-tests.sh
```

引脚以 [03 引脚分配表](docs/03-引脚分配表.md) 为准，协议以 [04 通信协议](docs/04-通信协议.md) 为准。

## 文档入口

- [03 引脚分配表](docs/03-引脚分配表.md)
- [04 通信协议](docs/04-通信协议.md)
- [07 IoT 设备安全与生命周期](docs/07-IoT设备安全与生命周期.md)
- [12 人员凭据与网关一致性](docs/12-人员凭据与网关一致性.md)
- [19 GEC-M4 外设逐线接线指南](docs/19-GEC-M4外设逐线接线指南.md)
- [26 ESP 自动联网与手机配网方案](docs/26-ESP自动联网与手机配网执行方案.md)
- [55 指纹考勤与共享密码方案](docs/55-指纹考勤与共享密码方案.md)
- [56 离线事件掉电恢复与实板对账](docs/56-离线事件掉电恢复与实板对账.md)

## 安全说明

- 本仓库不包含任何证书私钥、设备配置、管理员口令、运行数据或签名材料；请使用自己的本地配置与测试凭据。
- 配网相关本地头文件由工具生成（见 [联网方案](docs/26-ESP自动联网与手机配网执行方案.md)），不要提交真实 WiFi/网关配置。
- 开锁输出为模拟负载，本项目仅用于学习与研究，不用于真实门禁或生产环境。

## 许可证

本项目采用 **MIT + No Capture License (`MITNC-1.1`)**，完整条款见 [LICENSE](LICENSE)。该许可证为 source-available（非 OSI 认证开源），在 MIT 式宽松授权基础上排除特定非对称限制研究/访问的 AI 实验室。第三方组件（FreeRTOS、STM32CubeF4 HAL、Mbed TLS、RC522 驱动、Lucide 图标等）保留各自原有许可证。
