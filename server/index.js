#!/usr/bin/env node
import { loadConfig } from "./src/config.js";
import { log } from "./src/log.js";
import { startGateway } from "./src/runtime.js";

try {
  const gateway = await startGateway(loadConfig());
  async function shutdown(signal) {
    log.info("BOOT", "收到 " + signal + "，正在退出");
    try {
      await gateway.stop();
      process.exit(0);
    } catch (error) {
      log.error("BOOT", "关闭失败：" + error.message);
      process.exit(1);
    }
  }
  process.on("SIGINT", shutdown);
  process.on("SIGTERM", shutdown);
  process.on("unhandledRejection", err => log.error("BOOT", "未处理的拒绝：" + err));
} catch (error) {
  log.error("BOOT", "启动失败：" + error.message);
  process.exit(1);
}
