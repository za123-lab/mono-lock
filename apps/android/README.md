# 门序 MONO 安卓客户端

目标为同一受控局域网中的一台电脑网关。入口仅接受含显式端口的 RFC 1918 IPv4 HTTPS 根地址，端口 443 在浏览器中会被默认省略，当前请使用 8443 等非默认端口。扫码与手输共用校验和二次核对，登录沿用页面同源 WSS 会话。无后台推送。

连接页 → 扫描网关二维码或输入地址 → 核对 → 登录。手机管理台没有额外顶栏。“更多 → 断开网关”返回连接页，取消保留会话。退出登录仅退回登录页，可在此更换网关。横向宽屏可在系统设置中断开。名单文件在电脑端导入、导出。相机权限只在扫码时申请，系统权限界面保持原样。

## 构建

使用 JDK 17、Android SDK 35、Gradle Wrapper 8.10.2。设置 JAVA_HOME 和 ANDROID_HOME。Windows 中文路径下如果 Gradle 测试工作进程无法加载类，使用 subst 将仓库映射到空闲盘符，JDK、SDK、GRADLE_USER_HOME 同样使用英文路径。不要覆盖已有盘符。在仓库根目录运行：

~~~powershell
.\apps\android\gradlew.bat -p apps/android testDebugUnitTest lintDebug assembleDebug
.\apps\android\gradlew.bat -p apps/android assembleRelease
~~~

发布构建需要 MONO_KEYSTORE 指向仓库外已有签名库，别名 mono，MONO_STORE_PASSWORD 和 MONO_KEY_PASSWORD 仅经受限进程环境注入。未指定密钥时产生未签名产物。执行 apksigner verify --print-certs 后再用 adb install -r 安装，覆盖更新保持签名一致。不要自行卸载不同签名的已有应用。

默认配置只使用系统 CA。课程联调构建额外指定 MONO_DEMO_RES 为仓库外的独立资源目录，仅允许放置 raw/mono_ca.pem（经核验的公开 CA）和 xml/network_security_config.xml。后者沿用源码配置，在 trust-anchors 内增加一行 `<certificates src="@raw/mono_ca"/>`。只给这套台架使用。不要把签名库、CA 私钥、HTTPS 私钥放入资源目录。电脑证书的 IP SAN 须匹配实际 IPv4。更换 IP 时重新签发服务器证书并重启电脑网关，同一 CA 下无需重装 APK。
