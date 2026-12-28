#!/usr/bin/env node
// 本地服务端入口（01 §7.1）。
//   node index.js           正常启动（等板子接入）
//   node index.js --mock    无板子演示：起一个虚拟门锁连回自己
//
// 端口：TCP :4001 接 ESP8266（协议 v6.0）；HTTP + WebSocket :8080 给浏览器并托管 web/。


import { loadConfig } from "./src/config.js";
import { initLog, log } from "./src/log.js";
import { Store } from "./src/store.js";
import { loadOrInitMeta } from "./src/gateway-meta.js";
import { DeviceLink } from "./src/device.js";
import { Protocol } from "./src/protocol.js";
import { AlertManager } from "./src/alert.js";
import { BrowserHub } from "./src/ws.js";
import { createHttpServer, createLanHttpServer } from "./src/http.js";

async function main() {
  const cfg = loadConfig();
  initLog(cfg);

  log.info("BOOT", "二周目联网电子锁 · 服务端启动");
  log.info("BOOT", `模式 ${cfg.mock ? "mock（虚拟门锁）" : "正常（等待真板子）"}  Node ${process.version}`);

  const store = await new Store(cfg.dataDir, cfg).init();
  // 数据目录来源绑定：运行模式/已登记身份与档案不符时拒绝混写（docs/42 §3.A）。
  await loadOrInitMeta(cfg.dataDir, {
    mode: cfg.mock ? "mock" : "real", deviceId: cfg.deviceId ?? "unknown", records: store.records,
  });
  // 重启优先读已绑定的持久游标；仅旧库首次迁移才从 records 推导并标注不完整（docs/42 §3.B.5）。
  const persistedCursor = store.getCursor(cfg.deviceId);
  if (persistedCursor != null) {
    cfg.cursor = persistedCursor;
    log.info("BOOT", `从持久游标恢复 SYNC 游标 ${cfg.cursor}`);
  } else {
    cfg.cursor = store.records.reduce((n, r) =>
      r.deviceId === cfg.deviceId ? Math.max(n, r.eventId ?? 0) : n, 0);
    if (cfg.cursor > 0) log.warn("BOOT", `旧库首次迁移：从 records 推导游标 ${cfg.cursor}（不能证明历史完整）`);
  }
  const device = new DeviceLink(cfg, store);

  /** 供 Protocol 用的广播器，等 hub 建好再赋值。 */
  let hub = null;
  const broadcast = (msg) => hub?.broadcast(msg);

  const protocol = new Protocol(store, device, broadcast);
  // 告警业务层：独立订阅设备事件（与 protocol 同源），复用 STATE=8 派生锁定告警/恢复。
  const alerts = new AlertManager(store, { broadcast, deviceId: cfg.deviceId });
  device.on("event", (frame) => alerts.handleEvent(frame));
  hub = new BrowserHub(cfg, { device, protocol, store });

  // 设备重连握手并完成 SYNC 回放后，由 DeviceLink 发 STAT 校准；先挂监听再起设备端口。
  device.on("stat", (data) => {
    if (protocol.applyStat(data)) log.info("PROTO", "STAT 已校准设备快照");
  });

  // 先起设备端口：mock 要连回来，必须比它先监听
  await device.start();

  const httpServer = createHttpServer(cfg);
  hub.attach(httpServer, { kind: "local" }).startHeartbeat();

  // 受控局域网入口默认关闭；启用时独立 HTTPS 监听，与回环入口共用同一 BrowserHub。
  let lanServer = null;
  if (cfg.lan?.enabled) {
    lanServer = createLanHttpServer(cfg);
    hub.attach(lanServer, { kind: "lan" });
  }

  await new Promise((resolve, reject) => {
    httpServer.once("error", reject);
    httpServer.listen(cfg.webPort, "127.0.0.1", () => {
      log.info("HTTP", `页面与 WebSocket 监听 127.0.0.1:${cfg.webPort}`);
      log.info("HTTP", `浏览器打开 http://127.0.0.1:${cfg.webPort}`);
      resolve();
    });
  });

  if (lanServer) {
    await new Promise((resolve, reject) => {
      lanServer.once("error", reject);
      lanServer.listen(cfg.lan.port, cfg.lan.bind, () => {
        log.info("LAN", `受控局域网管理入口 https://${cfg.lan.bind}:${cfg.lan.port}`);
        log.info("LAN", `仅接受来源 ${cfg.lan.origins.join(", ")}`);
        resolve();
      });
    });
  }

  let mock = null;
  if (cfg.mock) {
    const { MockDevice } = await import("./src/mock.js");
    // mock.js 已原生接入 v6（自己即设备端，按 04 §1 明文仅限 127.0.0.1 回环）。
    mock = new MockDevice(cfg);
    for (const { id, name } of store.users) mock.st.users.set(String(id), { name });
    await mock.start();
    log.info("MOCK", "虚拟门锁就绪（仅演示用）");
  }

  const shutdown = async (sig) => {
    log.info("BOOT", `收到 ${sig}，正在退出`);
    hub.stop();
    mock?.stop();
    device.stop();
    httpServer.close();
    lanServer?.close();
    await store.flush();
    process.exit(0);
  };
  process.on("SIGINT", () => shutdown("SIGINT"));
  process.on("SIGTERM", () => shutdown("SIGTERM"));

  process.on("unhandledRejection", (err) => {
    log.error("BOOT", `未处理的 Promise 拒绝：${err?.stack ?? err}`);
  });
}

main().catch((err) => {
  log.error("BOOT", `启动失败：${err?.stack ?? err}`);
  process.exit(1);
});
