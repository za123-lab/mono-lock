#!/usr/bin/env node
// 本地服务端入口（01 §7.1）。
//   node index.js           正常启动（等板子接入）
//   node index.js --mock    无板子演示：起一个虚拟门锁连回自己
//
// 端口：TCP :4001 接 ESP8266（协议 v5.0）；HTTP + WebSocket :8080 给浏览器并托管 web/。


import { loadConfig } from "./src/config.js";
import { initLog, log } from "./src/log.js";
import { Store } from "./src/store.js";
import { DeviceLink } from "./src/device.js";
import { Protocol } from "./src/protocol.js";
import { BrowserHub } from "./src/ws.js";
import { createHttpServer } from "./src/http.js";

async function main() {
  const cfg = loadConfig();
  initLog(cfg);

  log.info("BOOT", "二周目联网电子锁 · 服务端启动");
  log.info("BOOT", `模式 ${cfg.mock ? "mock（虚拟门锁）" : "正常（等待真板子）"}  Node ${process.version}`);

  const store = await new Store(cfg.dataDir, cfg).init();
  cfg.cursor = cfg.mock ? 0 : store.records.reduce((n,r) =>
    r.deviceId === cfg.deviceId ? Math.max(n,r.eventId ?? 0) : n,0);
  const device = new DeviceLink(cfg);

  /** 供 Protocol 用的广播器，等 hub 建好再赋值。 */
  let hub = null;
  const broadcast = (msg) => hub?.broadcast(msg);

  const protocol = new Protocol(store, device, broadcast);
  hub = new BrowserHub(cfg, { device, protocol, store });

  // 先起设备端口：mock 要连回来，必须比它先监听
  await device.start();

  // 把 STAT 应答解析挂到「浏览器发 STAT」这条路上（见 ws.js），
  // 另外设备重连握手后主动拉一次，用同一套解析。
  device.on("hello", () => {
    setTimeout(async () => {
      const res = await device.send("STAT", [], { silent: true });
      if (res.ok) protocol.applyStat(res.data);
    }, 300);
  });

  const httpServer = createHttpServer(cfg);
  hub.attach(httpServer).startHeartbeat();

  await new Promise((resolve, reject) => {
    httpServer.once("error", reject);
    httpServer.listen(cfg.webPort, "127.0.0.1", () => {
      log.info("HTTP", `页面与 WebSocket 监听 127.0.0.1:${cfg.webPort}`);
      log.info("HTTP", `浏览器打开 http://127.0.0.1:${cfg.webPort}`);
      resolve();
    });
  });

  let mock = null;
  if (cfg.mock) {
    const { MockDevice } = await import("./src/mock.js");
    // mock.js 已原生接入 v5（自己即设备端，按 04 §1 明文仅限 127.0.0.1 回环）。
    // 08 交接表 §1 记录的 DemoLock 过渡适配器已随原生实现完成而移除。
    mock = await new MockDevice(cfg).start();
    log.info("MOCK", "虚拟门锁就绪（仅演示用）");
  }

  const shutdown = async (sig) => {
    log.info("BOOT", `收到 ${sig}，正在退出`);
    hub.stop();
    mock?.stop();
    device.stop();
    httpServer.close();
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
