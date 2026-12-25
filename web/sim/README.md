# 模拟器界面（web/sim）

按 [docs/28 双窗设计](../../docs/28-模拟器与管理台前端设计.md) 实现的**独立固件模拟器界面**。左边管理台回答问题“谁能进、何时进”，本页回答“我做了什么、锁有什么反应”。

- **零依赖**：纯 HTML + 原生 CSS + 原生 ES module（`index.html` / `sim.css` / `sim.js`），无前端框架、无外部字体/图片；锁体为本地内联 SVG。
- **结果来自真实固件 C**：页面经本机 Node 桥（`/sim/ws`）驱动 SIM-1（`firmware/build/sim/lock_sim --interactive`）。开锁 / 拒绝 / 回锁全部由固件 `lock_integ` 编排产生，页面只渲染其 stdout JSON，**不推算、不直写 unlock**。
- **视觉**：纸白 `#f6f4ef` + 一块深墨锁面 + 一条细门框刻线；授权时锁舌收回、门开时门框错位；状态色沿用绿/红语义，橙色只作焦点细线。深墨块是解释“两种状态”的示意图，不是真实位置反馈。

## 启动（本机演示，无需开发板）

```bash
# 在 e 工作树根目录；首次会调用 tools/run-lock-sim.sh --build 构建 SIM-1
node tools/demo-show.mjs                       # http://127.0.0.1:18450/sim/index.html
node tools/demo-show.mjs --port 18500          # 换端口
node tools/demo-show.mjs --no-sim              # 只托管页面（布局预览，状态显示“模拟器未连接”）
```

Windows 下 Node 会用 WSL（`Ubuntu-24.04`）拉起 SIM-1；可用环境变量 `SIM_WSL_DISTRO` / `SIM_CMD` 覆盖。结束后 Ctrl+C 一并结束子进程。

## 操作

- 4×4 实键盘按钮 / 物理键盘：数字、`Enter`=`#`、`Backspace`=`*`、`A`~`D`。
- 演示卡：选卡后“贴卡”（保持再点变“移开”）；陌生卡取 `11223344`。
- 指纹：已登记 / 未匹配 / 无响应 → 发一次模块结论。
- 门磁：开门（远）/ 关门（近）；时间：+5/+30/+60 秒。
- “展开调试”：查看 seq/nowMs/authCode/失败数/截止/语音号与 SIM-1 原始 JSON，并可发原始命令（受 `server/src/sim-bridge.js` 白名单约束）。
- 进程退出：显示“模拟器已停止”，冻结最后结果、禁用设备操作，只留“重新启动”。

## 本机桥接边界

WebSocket `/sim/ws` 与 v6 线上 `/v6/ws` **隔离**，只绑定本机回环，无鉴权、不复用管理会话。消息格式与白名单见 [docs/04 附录 A](../../docs/04-通信协议.md)。

## 待 01 联调接入

- 管理台页眉的“打开模拟器”文字链接（需与 [docs/29](../../docs/29-管理台视觉改版执行方案.md) 06A 的 index.html 一并接入，避免抢改）。
- 断网补传积压、勿扰、网络断开等本机模拟项：C 模拟器暂不具备，页面标“未接入”，待 05 协议适配器。
- 视觉截图（桌面/半屏/手机与锁定、断线态）由 01 联调后补 `docs/assets/ui/`。