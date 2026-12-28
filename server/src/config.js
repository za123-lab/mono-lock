import { adminPassword } from "../../web/contract.mjs";
// 全局配置：环境变量优先，其次命令行参数，最后默认值。
// 不把 WiFi 密码、管理员密码写进仓库；管理员密码由 MCU 侧 AUTH 决定（协议 §7）。

import fs from "node:fs";
import net from "node:net";
import path from "node:path";
import { fileURLToPath } from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));

/** 仓库根目录（server/ 的上一级）。 */
export const ROOT = path.resolve(here, "..", "..");

/**
 * 解析命令行：支持 `--key value` 与 `--flag`。
 * @param {string[]} argv
 */
export function parseArgs(argv) {
  /** @type {Record<string, string|boolean>} */
  const out = {};
  for (let i = 0; i < argv.length; i++) {
    const token = argv[i];
    if (!token.startsWith("--")) continue;
    const key = token.slice(2);
    const next = argv[i + 1];
    if (next && !next.startsWith("--")) {
      out[key] = next;
      i++;
    } else {
      out[key] = true;
    }
  }
  return out;
}

/**
 * @param {string[]} argv
 */
export function loadConfig(argv = process.argv.slice(2)) {
  const args = parseArgs(argv);
  const num = (v, fallback) => {
    const n = Number(v);
    return Number.isFinite(n) && n > 0 ? n : fallback;
  };

  const mock = Boolean(args.mock) || process.env.MOCK === "1";

  // 受控局域网管理入口（04 §7.1）：默认关闭；启用时必须完整配置并 fail-closed。
  const lanEnabled = Boolean(args["lan-enable"]) || process.env.LAN_MANAGEMENT === "1";
  const lanBind = String(args["lan-bind"] ?? process.env.LAN_BIND ?? "").trim();
  const lanPortRaw = args["lan-port"] ?? process.env.LAN_HTTPS_PORT;
  const lanPort = lanPortRaw === undefined || lanPortRaw === "" ? 8443 : Number(lanPortRaw);
  if (lanPortRaw !== undefined && lanPortRaw !== "" &&
      (!Number.isInteger(lanPort) || lanPort < 1 || lanPort > 65_535)) {
    throw new Error("LAN_HTTPS_PORT 必须是 1～65535 的整数");
  }
  const lanCert = String(args["lan-cert"] ?? process.env.LAN_CERT ?? "").trim();
  const lanKey = String(args["lan-key"] ?? process.env.LAN_KEY ?? "").trim();
  const lanOrigins = String(args["lan-origin"] ?? process.env.LAN_ORIGINS ?? "")
    .split(",")
    .map((s) => s.trim())
    .filter(Boolean);
  if (lanEnabled) {
    if (net.isIP(lanBind) !== 4 || lanBind === "0.0.0.0") {
      throw new Error("LAN_BIND 必须是显式指定的局域网 IPv4 单播地址（禁止 0.0.0.0/::）");
    }

    if (!lanCert || !lanKey) throw new Error("启用局域网管理必须配置 LAN_CERT 与 LAN_KEY");
    for (const file of [lanCert, lanKey]) {
      try {
        fs.accessSync(file, fs.constants.R_OK);
      } catch {
        throw new Error(`局域网管理证书或私钥不可读：${file}`);
      }
    }
    if (!lanOrigins.length) throw new Error("启用局域网管理必须配置至少一个精确 LAN_ORIGINS");
    const expectedOrigin = `https://${lanBind}:${lanPort}`;
    for (let i = 0; i < lanOrigins.length; i++) {
      const origin = lanOrigins[i];
      let parsed;
      try {
        parsed = new URL(origin);
      } catch {
        throw new Error(`LAN_ORIGINS 不是合法来源：${origin}`);
      }
      if (parsed.protocol !== "https:" || parsed.origin !== origin.replace(/\/$/, "")) {
        throw new Error(`LAN_ORIGINS 必须是精确的 https 来源（不带路径）：${origin}`);
      }
      if (parsed.origin !== expectedOrigin) {
        throw new Error(`LAN_ORIGINS 必须与 LAN_BIND:LAN_HTTPS_PORT 一致：期望 ${expectedOrigin}`);
      }
      lanOrigins[i] = parsed.origin;
    }
    if (lanPort === num(args.web ?? process.env.PORT_WEB, 8080) ||
        lanPort === num(args.tcp ?? process.env.PORT_TCP, 4001)) {
      throw new Error("LAN_HTTPS_PORT 不得与 --web/--tcp 端口重复");
    }
  }

  if (mock && !adminPassword(process.env.MOCK_ADMIN_PASSWORD)) {
    throw new Error("请在 MOCK_ADMIN_PASSWORD 设置 15～64 个字符的独立演示口令");
  }
  // 维护口令（若配置）必须满足与管理员口令同等的强度：15～64 个可打印字符，拒绝单字符。
  if (process.env.LOCK_MAINT_PASSWORD !== undefined && process.env.LOCK_MAINT_PASSWORD !== "" &&
      !adminPassword(process.env.LOCK_MAINT_PASSWORD)) {
    throw new Error("LOCK_MAINT_PASSWORD 必须为 15～64 个可打印字符的本地维护口令");
  }
  return {
    /**
     * 设备 TCP 端口（协议 §1）。
     * 注意：Windows 上 127.0.0.1:4001 常被别的常驻程序（例如 QQ 的本地代理）占着，
     * 而它的绑定只覆盖 loopback，`netstat` 会显示成「已占用」但局域网仍可连通。
     * 这两个端口都可用 `--tcp` / `--web` 或环境变量覆盖。
     */
    tcpPort: num(args.tcp ?? process.env.PORT_TCP, 4001),
    /** HTTP + WebSocket 共用端口（协议 §1）。 */
    webPort: num(args.web ?? process.env.PORT_WEB, 8080),
    /** 监听地址；0.0.0.0 仅用于真机设备端口。 */
    host: args.host ?? process.env.HOST ?? "0.0.0.0",
    /** 静态页面根目录。 */
    webDir: path.join(ROOT, "web"),
    /** 数据目录：records/users/attendance/labels 落这里（不进 git）。 */
    dataDir: path.resolve(args.data ?? process.env.DATA_DIR ?? path.join(ROOT, "server", "data", mock ? "mock-u32" : "device-u32")),
    /** 心跳间隔：服务端每 10 s 发 PING（协议 §6）。 */
    pingMs: num(process.env.PING_MS, 10_000),
    /** 下行静默超时：每个周期都发 PING，判断设备失联靠应答缺失，不靠「没流量」。 */
    deviceSilenceMs: num(process.env.DEVICE_SILENCE_MS, 30_000),
    /** 只读查询超时与重发次数（协议 §6）：3 s 未应答重发同一帧（seq 不变），最多 2 次。 */
    cmdTimeoutMs: num(process.env.CMD_TIMEOUT_MS, 3_000),
    cmdRetries: num(process.env.CMD_RETRIES, 2),
    /** 浏览器管理员会话时长：300 s 无管理动作失效（协议 §6）。 */
    sessionMs: num(process.env.SESSION_MS, 300_000),
    /** 对时间隔：每小时重发 TIME（协议 §6）。 */
    timeSyncMs: num(process.env.TIME_SYNC_MS, 3_600_000),
    /** SYNC 回放完成等待上限；超时强制断线重连（协议 §6）。 */
    syncTimeoutMs: num(process.env.SYNC_TIMEOUT_MS, 15_000),
    /** 记录环形上限（01 §7.1）。 */
    maxRecords: num(process.env.MAX_RECORDS, 2000),
    /** 浏览器日志环形上限。 */
    maxLogs: num(process.env.MAX_LOGS, 500),
    /** mock 模式：不带板子演示。 */
    mock,
    scripted: mock && args.scripted === true,
    deviceId: mock ? "mock-01" : process.env.LOCK_ID,
    fingerprint: process.env.LOCK_SHA256?.toUpperCase(),
    ca: process.env.LOCK_CA,
    cert: process.env.LOCK_CERT,
    key: process.env.LOCK_KEY,
    /** 本地维护恢复口令（仅回环、独立于管理口令）：CONFLICT 人工确认后从 0 重拉用；未配置则禁用维护入口。 */
    maintPassword: process.env.LOCK_MAINT_PASSWORD || undefined,
    /**
     * 允许跨源访问管理页面的 Origin 白名单（04 §7、07 §2）。
     * 默认空 = 只允许同源；扩展来源逐个显式填写，不接受通配符。
     */
    allowedOrigins: String(args["allow-origin"] ?? process.env.ALLOW_ORIGIN ?? "")
      .split(",")
      .map((s) => s.trim())
      .filter(Boolean),
    // 旧 ws/mock 的 info/debug 含密码。ws.js 已改为只记操作名/结果/时延（07 §2），
    // 所以开发期可显式开启 debug；默认仍压到 warn，避免把敏感参数漏进日志。
    logLevel: (args["log-level"] ?? process.env.LOG_LEVEL) === "debug"
      ? "debug"
      : (args["log-level"] ?? process.env.LOG_LEVEL) === "error"
        ? "error"
        : "warn",
    /** 受控局域网管理入口（04 §7.1）：默认关闭，仅绑定显式 IPv4 地址并提供 HTTPS/WSS。 */
    lan: {
      enabled: lanEnabled,
      bind: lanBind || null,
      port: lanPort,
      cert: lanCert || null,
      key: lanKey || null,
      origins: lanOrigins,
    },
  };
}
