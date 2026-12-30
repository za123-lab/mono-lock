# 门序 MONO · Windows x64 开发版

在仓库根目录依次运行以下命令。使用 Node 22、Windows x64 和 npm。构建机需要能下载 Electron 和 NSIS 依赖，安装后的电脑无需另装 Node。

~~~powershell
npm.cmd --prefix server ci
npm.cmd --prefix apps/desktop ci
npm.cmd --prefix apps/desktop run dist:win
npm.cmd --prefix apps/desktop run smoke
~~~

dist/Mono-Setup-1.1.0-dev.1.exe 是未签名安装包。请校验交付摘要。NSIS 在英文临时目录生成，输出日志末行列出完整路径。若路径导致调试器无法附加，运行 node apps/desktop/smoke.cjs "临时输出目录\win-unpacked\MonoLock.exe"。冒烟使用随机回环端口和独立临时数据。

首次打开选演示，输入本次使用的 15～64 位管理员口令，启动后用同一口令登录。端口被占可改为 4101 和 8081。真机先停旧网关，按 [server](../../server/README.md) 选择设备 CA、网关证书与私钥，填设备 ID 和指纹。端口变动须同时核对门锁配置。网关运行不代表门锁已就绪。

默认手机入口关闭。启用时选择电脑所在私网地址及包含该 IP 的有效 HTTPS 证书和私钥，使用 8443。启动后从“门序 → 网关设置与二维码”查看地址。手机需信任签发 CA。地址变化后重新配置。不得将私钥放在手机。停止前核对未决动作。关闭窗口隐藏到托盘并销毁业务页，再打开需登录。彻底退出用托盘菜单。

数据位于 Electron userData（通常为 %APPDATA%\门序 MONO），gateway.json 只留配置与证书路径。旧库迁移必须先停两端并备份，核对设备 ID，完整复制原 server/data/device-u32 到空的 device-u32 目录，演示使用 mock-u32。启动后对照人员、考勤、记录末号与游标。不得覆盖已有库或双开写入。回退时先停应用，保全最新目录，核对差异再恢复原命令行网关。
