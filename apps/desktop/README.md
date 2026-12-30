# 门序 MONO · Windows x64 开发版

在仓库根目录依次运行以下命令。使用 Node 22、Windows x64 和 npm。构建机需要能下载 Electron 和 NSIS 依赖，安装后的电脑无需另装 Node。

~~~powershell
npm.cmd --prefix server ci
npm.cmd --prefix apps/desktop ci
npm.cmd --prefix apps/desktop run dist:win
npm.cmd --prefix apps/desktop run smoke
~~~

dist/Mono-Setup-1.1.0-dev.3.exe 是未签名安装包。请校验交付摘要。NSIS 在英文临时目录生成，输出日志末行列出完整路径。若路径导致调试器无法附加，运行 node apps/desktop/smoke.cjs "临时输出目录\win-unpacked\MonoLock.exe"。冒烟使用随机回环端口和独立临时数据。

首次打开默认连接实板。需要虚拟网关时，按下文打开本机维护，选择虚拟网关，输入本次使用的 15～64 位管理员口令，启动后用同一口令登录。端口被占可改为 4101 和 8081。真机先停旧网关，按 [server](../../server/README.md) 选择设备 CA、网关证书与私钥，填设备 ID 和指纹。端口变动须同时核对门锁配置。网关运行不代表门锁已就绪。

默认手机入口关闭。启用时选择电脑所在私网地址及包含该 IP 的有效 HTTPS 证书和私钥，使用 8443。启动后从右上角“网关”查看地址。手机需信任签发 CA。地址变化后重新配置。不得将私钥放在手机。停止前核对未决动作。关闭窗口隐藏到托盘并销毁业务页，再打开需登录。彻底退出用托盘菜单。

数据位于 Electron userData（通常为 %APPDATA%\门序 MONO），gateway.json 只留配置与证书路径。

## 本机维护与迁移

网关停止时，在设置页 5 次连续点击 GATEWAY（间隔小于 800 毫秒），或按 Ctrl+Shift+M。这里的隐藏入口用于减少误操作，不提供身份认证。业务页和手机端均无本机文件 IPC。关闭维护或停止虚拟网关后恢复实板模式，虚拟配置不会写入 gateway.json。

1. 确认原命令行网关已经停机，点击“一键导入实板配置”。首次无法定位时选择项目根目录。程序只解析 .security/net/gateway.env 的设备 ID、指纹、端口。按既有目录定位 CA、设备公钥证书和服务端密钥，优先选择 _scratch/people-060/certs/server-060.crt。只保存路径和非敏感设置，不运行旧脚本、不复制密钥。
2. 自动检测监听地址、端口、证书有效期、设备 CA 签发关系、服务端名称与私钥、设备身份与指纹。手机证书从本机 MonoClassroom/app63 读取，优先选匹配 IP，默认关闭手机访问。启用后先验证 IP SAN 和密钥。手工更换证书需确认手机信任其 CA。换网后重新签发、选择新证书并复检。检测只短暂试绑定，实际启动时再次校验。
3. 首次导入从 _scratch/lab-board-cbf3cc3/data 读取原库。先核对 real 和设备 ID、游标，再复制到 userData/backups/时间戳/data，旁边的 manifest.json 记录哈希和总数。从备份复制到临时目录，核对原库未变后重命名为 device-u32。非空目标只核对，绝不覆盖、合并或回滚已有记录。导入后核对人数、记录、游标再启动。
4. 回退时保持两端停机并先备份最新数据。只有确认没有新增授权、人员或事件差异后才可使用原库；有变化先按文档 56 对账。禁止两个网关并行操作同一实板。

运行 node --test apps/desktop/board.test.cjs 复核迁移保护和检测错误路径。
