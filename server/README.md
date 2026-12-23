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
