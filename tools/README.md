# 脚本与工具

协议以 [04 通信协议](../docs/04-通信协议.md) 为准。

## 固件（Keil MDK + J-Link）

```powershell
pwsh -NoProfile -File tools/build-keil.ps1 [-Rebuild] [-Target Lock_F407ZE] [-Uv4Path <UV4.exe>]
pwsh -NoProfile -File tools/flash-jlink.ps1 [-NoBuild] [-JLinkPath <JLink.exe>] [-HexPath <hex>]
```

- `build-keil.ps1`：调用 `UV4.exe -b/-r` 编译 `firmware/mdk/lock.uvprojx`，检查退出码和 `Objects\lock.axf`/`lock.hex`。
- `flash-jlink.ps1`：用 J-Link Commander 以 SWD 下载并复位运行。
- 默认路径可用参数或环境变量 `KEIL_UV4` / `JLINK_EXE` 覆盖。详见 [firmware/mdk/README.md](../firmware/mdk/README.md)。

## 主机测试

```bash
bash tools/run-native-tests.sh
bash tools/run-lock_access.sh
bash tools/run-lock_access_fault.sh
bash tools/run-lock_pin_policy.sh
bash tools/run-lock-pin-bridge.sh
bash tools/run-lock_alert_port.sh
bash tools/run-lock_alert.sh
```

其余 `run-*.sh` 脚本为对应固件模块与协议联调测试入口；`v6-host-device.mjs` 为主机端到端 v6 设备测试。

## 配网与调试

- `net-provision.mjs`：在本机生成配对配置与本地头文件，默认写入 `.security/net/`（已忽略，不入库）。
- `esp-echo-server.mjs`：本机 TCP 回声测试服务（默认 4002，仅测试网络）。
- `hex-catalog.json`：本地烧录镜像目录配置。

## 服务端与管理台

```bash
cd server
npm ci
npm run check
npm test
```
