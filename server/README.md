# 本地服务端

Node.js ≥ 20，先在本目录运行 `npm ci` 和 `npm run check`。设备端口采用 [v6](../docs/04-通信协议.md)，页面仅在 <http://127.0.0.1:8080> 开放。模拟模式使用本机回环与独立演示数据。版本变更及实板待验项详见 [交接表](../docs/09-IoT改造与重写交接.md)，目前只限测试。

## 真机模式的配置

| 环境变量 | 内容 |
|---|---|
| LOCK_CA | 用来验证设备证书的 CA PEM 文件路径 |
| LOCK_CERT | 服务端证书链 PEM 文件路径 |
| LOCK_KEY | 服务端私钥 PEM 文件路径，仅运行账户可读 |
| LOCK_ID | 预登记设备 ID，必须与 HELLO 首参一致 |
| LOCK_SHA256 | 设备叶证书 SHA-256 指纹，32 组两位十六进制以冒号分隔 |

缺少配置时拒绝启动真机监听。禁止提交证书私钥或把演示口令用于真机。测试通过情况见 09 §4。

## 启动参数

```bash
node index.js                                    # 需先配置以下五个 LOCK_* 环境变量
node index.js --mock    # 先按根目录说明设置 MOCK_ADMIN_PASSWORD，--scripted 可选随机演示事件
node index.js --tcp 4101 --web 8180              # 换端口
DATA_DIR=/path/to/data node index.js             # 指定数据目录
LOG_LEVEL=warn node index.js                     # 过渡期限制日志等级
```

| 参数 | 环境变量 | 默认 | 说明 |
|---|---|---|---|
| `--mock` | `MOCK=1` | 关 | 虚拟门锁模式 |
| `--tcp` | `PORT_TCP` | 4001 | 设备接入端口 |
| `--web` | `PORT_WEB` | 8080 | HTTP + WebSocket 端口 |
| `--host` | `HOST` | 0.0.0.0 | 仅真机设备端口，建议显式指定实验网卡 |
| `--data` | `DATA_DIR` | `server/data/mock-u32` 或 `server/data/device-u32` | 单实例独占，禁止复用 v5 数据目录 |
| `--log-level` | `LOG_LEVEL` | warn | 迁移期间仅 warn / error |

> Windows 提示：`127.0.0.1:4001` 常被别的常驻程序（如 QQ 的本地代理）占用，`netstat` 会显示端口已被监听。
> 它只绑 loopback，不影响局域网设备接入，但本机脚本连 127.0.0.1:4001 会被它截走 —— 联调时用 `--tcp 4101` 换开即可。
## 受控局域网管理入口（手机，默认关闭）

协议边界见 [04 §7.1](../docs/04-通信协议.md)。入口独立监听 HTTPS/WSS，仅开放现有管理台所需静态文件；模拟器、`/sim/ws`、调试页、原始日志和维护恢复不开放。原 `127.0.0.1:8080` 本机入口不变。

| 参数 | 环境变量 | 说明 |
|---|---|---|
| `--lan-enable` | `LAN_MANAGEMENT=1` | 启用开关；不配则完全不监听局域网 |
| `--lan-bind` | `LAN_BIND` | 必填，显式局域网 IPv4 单播地址（拒绝 `0.0.0.0`/`::`） |
| `--lan-port` | `LAN_HTTPS_PORT` | 默认 8443，不得与 `--web`/`--tcp` 重复 |
| `--lan-cert` | `LAN_CERT` | 服务端证书链 PEM 路径 |
| `--lan-key` | `LAN_KEY` | 服务端私钥 PEM 路径，仅运行账户可读 |
| `--lan-origin` | `LAN_ORIGINS` | 必填，精确 HTTPS 来源，须与绑定 IP:端口一致；多个用逗号分隔 |

**开启与回退五步**

1. 确认手机与电脑接入同一受控局域网，手机关闭移动数据；在电脑上确定本机局域网 IP（如 `192.168.1.10`）。
2. 用受信任 CA 为该 IP 签发服务端证书（SAN 必须包含该 IP），把证书链和私钥放在仅运行账户可读路径；**私钥不复制到手机**。测试自签 CA 只在用户明确同意后安装到测试手机，验证后从系统信任中移除。
3. 启动：`LAN_MANAGEMENT=1 LAN_BIND=192.168.1.10 LAN_HTTPS_PORT=8443 LAN_CERT=/path/lan.crt LAN_KEY=/path/lan.key LAN_ORIGINS=https://192.168.1.10:8443 node index.js --mock`（真机模式同时配置 `LOCK_*`）。
4. 先确认原入口 `http://127.0.0.1:8080` 正常；手机浏览器打开 `https://192.168.1.10:8443/`，地址栏证书无警告后登录。
5. 关闭/回退：停止进程并去掉全部 `LAN_*` 后重启，只保留本机回环入口。换 IP 后同步更新 `LAN_BIND`、`LAN_ORIGINS` 与证书 SAN。

错误配置（缺证书/私钥、绑定通配地址、来源与绑定不一致、端口冲突）会让进程明确报错退出，不会回退到明文或公网监听。不修改系统防火墙、不做端口映射。

## 测试

```bash
npm run check
npm test
node --test --test-concurrency=1 test/lan-management.test.js   # 临时自签证书 + 临时数据目录
```
