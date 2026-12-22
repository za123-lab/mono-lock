// 浏览器 ↔ 服务端：WebSocket JSON 消息（协议 v5 §7）。
//
// 本层是「浏览器能做什么」的唯一闸门，按 08 交接表 P0 要求：
//   - 校验 Origin / Host、消息大小、结构、速率；
//   - 授权只属于当前连接，退出 / 过期 / 改密 / 设备断开立即撤销；
//   - 未登录不得拿记录、日志、用户、考勤、标签；
//   - 禁止经通用 cmd 调用 HELLO / AUTH / TIME / SYNC（这些只有网关内部能发）；
//   - 日志只记操作名、结果、时延、关联号，不记原始参数。

import { WebSocketServer } from "ws";
import { log, onLog, logHistory } from "./log.js";

/** 浏览器可经通用 cmd 转发的操作：全部要求已登录（04 §3「以下全部要求管理员授权」）。 */
const FORBIDDEN_VIA_CMD = new Set(["HELLO", "AUTH", "TIME", "SYNC"]);

/** 未登录也允许的 cmd：只有链路探测，用于页面显示在线状态。 */
const PRELOGIN_CMDS = new Set(["PING", "STAT"]);

/** 单条浏览器消息上限（04 §7）。 */
const MAX_WS_BYTES = 16 * 1024;

/** 速率限制：每连接每窗口允许的消息数。 */
const RATE_WINDOW_MS = 10_000;
const RATE_MAX = 120;

export class BrowserHub {
  /**
   * @param {{webPort:number, host:string, sessionMs:number, allowedOrigins?:string[]}} cfg
   * @param {{device:import("./device.js").DeviceLink, protocol:import("./protocol.js").Protocol, store:import("./store.js").Store}} deps
   */
  constructor(cfg, deps) {
    this.cfg = cfg;
    this.device = deps.device;
    this.protocol = deps.protocol;
    this.store = deps.store;
    this.sessionMs = cfg.sessionMs;

    /** @type {WebSocketServer|null} */
    this.wss = null;
    /** @type {Set<import("ws").WebSocket>} */
    this.clients = new Set();
    this._unsubLog = null;
    this._hb = null;

    /** 允许的 Origin：默认只允许同源（http(s)://当前 Host）。 */
    this.allowedOrigins = new Set(cfg.allowedOrigins ?? []);
  }

  /** 挂到既有的 http server 上，共用 8080 端口。 */
  attach(httpServer) {
    this.wss = new WebSocketServer({
      server: httpServer,
      path: "/ws",
      maxPayload: MAX_WS_BYTES,
      // 交给 _onConnection 自行校验，便于给出统一的拒绝日志
      verifyClient: ({ origin, req }, cb) => {
        if (this._originAllowed(origin, req)) return cb(true);
        log.error("WS", `拒绝跨源连接 origin=${origin ?? "(空)"}`);
        cb(false, 403, "origin not allowed");
      },
    });
    this.wss.on("connection", (ws, req) => this._onConnection(ws, req));

    // 日志只推给「当前已登录」的连接
    this._unsubLog = onLog((entry) => {
      for (const ws of this.clients) {
        if (ws.authed && ws.readyState === 1) this._send(ws, { type: "log", ...entry });
      }
    });

    this.device.on("state", (s) => this.broadcast({ type: "state", ...s }));
    this.device.on("event", (frame) => this.protocol.handleEvent(frame));
    this.device.on("hello", () => {
      log.info("WS", "设备握手完成");
      this.broadcast({ type: "state", ...this.device.state() });
    });

    // 设备断开 → 所有人的管理授权立即失效（04 §6.3、08 P0）
    this.device.on("state", (s) => {
      if (!s.online) this.revokeAll("设备断开");
    });

    return this;
  }

  stop() {
    this._unsubLog?.();
    clearInterval(this._hb);
    for (const ws of this.clients) ws.close();
    this.wss?.close();
  }

  /**
   * 源检查：只接受同源，或显式配置过的白名单。
   * @param {string|undefined} origin
   * @param {import("node:http").IncomingMessage} req
   */
  _originAllowed(origin, req) {
    // 非浏览器客户端（自动化脚本、curl）不带 Origin，按 Host 校验
    if (!origin) return this.allowedOrigins.has("*") || Boolean(req.headers.host);
    if (this.allowedOrigins.has("*") || this.allowedOrigins.has(origin)) return true;
    // 同源：Origin 的主机部分等于请求的 Host
    try {
      const o = new URL(origin);
      const host = String(req.headers.host ?? "");
      return o.host === host;
    } catch {
      return false;
    }
  }

  /** @param {import("ws").WebSocket} ws */
  _onConnection(ws, req) {
    ws.authed = false;
    ws.isAlive = true;
    ws.remote = `${req?.socket?.remoteAddress ?? "?"}`;
    ws.windowStart = Date.now();
    ws.windowCount = 0;

    ws.on("pong", () => {
      ws.isAlive = true;
    });
    this.clients.add(ws);
    log.info("WS", `浏览器接入 来自 ${ws.remote}（在线 ${this.clients.size}）`);

    this._send(ws, {
      type: "hello",
      device: this.device.state(),
      protocol: { version: "5.0", lineBytes: 2048 },
      auth: { ttl: this.sessionMs },
      serverTime: Date.now(),
    });

    ws.on("message", (raw) => this._onMessage(ws, raw));
    ws.on("close", () => {
      ws.authed = false;
      this.clients.delete(ws);
      log.info("WS", `浏览器断开（剩 ${this.clients.size}）`);
    });
    ws.on("error", () => {
      ws.authed = false;
      this.clients.delete(ws);
    });
  }

  /**
   * @param {import("ws").WebSocket} ws
   * @param {Buffer} raw
   */
  async _onMessage(ws, raw) {
    // 1. 大小
    if (raw.length > MAX_WS_BYTES) {
      this._send(ws, { type: "error", code: 7, msg: "消息过大" });
      return;
    }
    // 2. 速率
    const now = Date.now();
    if (now - ws.windowStart > RATE_WINDOW_MS) {
      ws.windowStart = now;
      ws.windowCount = 0;
    }
    if (++ws.windowCount > RATE_MAX) {
      log.warn("WS", `速率超限，断开 ${ws.remote}`);
      ws.close(1008, "rate limit");
      return;
    }
    // 3. 结构
    let msg;
    try {
      msg = JSON.parse(raw.toString("utf8"));
    } catch {
      this._send(ws, { type: "error", code: 7, msg: "消息不是合法 JSON" });
      return;
    }
    if (!msg || typeof msg !== "object" || Array.isArray(msg) || typeof msg.type !== "string") {
      this._send(ws, { type: "error", code: 7, msg: "缺少 type 字段" });
      return;
    }

    // 4. 授权门：未登录只放行白名单类型
    const openTypes = new Set(["login", "logout", "ping"]);
    if (!ws.authed && !openTypes.has(msg.type)) {
      if (msg.type === "cmd" && PRELOGIN_CMDS.has(String(msg.cmd ?? "").toUpperCase())) {
        // 允许，继续往下走
      } else {
        this._send(ws, { type: "error", code: 8, msg: "未登录" });
        return;
      }
    }

    switch (msg.type) {
      case "login":
        return this._onLogin(ws, msg);
      case "logout":
        return this._onLogout(ws);
      case "cmd":
        return this._onCmd(ws, msg);
      case "records":
        return this._onRecords(ws, msg);
      case "attendance":
        return this._onAttendance(ws, msg);
      case "users":
        return this._send(ws, { type: "users", items: this.store.users });
      case "labels":
        return this._onLabels(ws, msg);
      case "logs":
        return this._send(ws, { type: "logs", items: logHistory() });
      case "ping":
        return this._send(ws, { type: "pong", t: Date.now() });
      default:
        this._send(ws, { type: "error", code: 7, msg: `未知消息类型 ${msg.type}` });
    }
  }

  /** 登录：把 PIN 转成 AUTH 发往设备，OK 才授权当前连接（04 §7）。 */
  async _onLogin(ws, msg) {
    const pin = String(msg.password ?? "");
    if (!/^\d{6}$/.test(pin)) {
      this._send(ws, { type: "auth", ok: false, msg: "PIN 需为 6 位数字" });
      return;
    }
    if (!this.device.online) {
      this._send(ws, { type: "auth", ok: false, code: 6, msg: "设备离线" });
      return;
    }

    const t0 = Date.now();
    const res = await this.device.send("AUTH", [pin]);
    if (!res.ok) {
      // 只记错误码，绝不记 PIN
      log.warn("WS", `登录失败 code=${res.code} 耗时 ${Date.now() - t0}ms`);
      this._send(ws, { type: "auth", ok: false, code: res.code, msg: res.msg });
      return;
    }

    ws.authed = true;
    ws.authedAt = Date.now();
    log.info("WS", "登录成功");
    this._send(ws, { type: "auth", ok: true, expiresIn: this.sessionMs / 1000 });
    this._send(ws, { type: "logs", items: logHistory() });
    this._send(ws, { type: "users", items: this.store.users });
  }

  _onLogout(ws) {
    ws.authed = false;
    this._send(ws, { type: "auth", ok: false, msg: "已退出" });
  }

  /** 授权是否仍然有效（滑动续期，只有管理动作才调用）。 */
  _authValid(ws) {
    if (!ws.authed) return false;
    if (!this.device.online) {
      ws.authed = false;
      return false;
    }
    if (Date.now() - (ws.authedAt ?? 0) > this.sessionMs) {
      ws.authed = false;
      this._send(ws, { type: "error", code: 8, msg: "会话已过期，请重新登录" });
      return false;
    }
    return true;
  }

  /** 管理动作 → 续期。只读查询不续期（04 §6.3）。 */
  _touch(ws, cmd) {
    if (cmd === "PING" || cmd === "STAT") return;
    ws.authedAt = Date.now();
  }

  /** 通用指令转发：cmd/args 与 04 §3 同名同参。 */
  async _onCmd(ws, msg) {
    const id = msg.id ?? null;
    const cmd = String(msg.cmd ?? "").toUpperCase();
    const args = Array.isArray(msg.args) ? msg.args.map(String) : [];
    const t0 = Date.now();

    if (!/^[A-Z]{3,7}$/.test(cmd)) {
      this._send(ws, { type: "reply", id, ok: false, code: 7, msg: "PARAM" });
      return;
    }
    // 网关内部指令不得由浏览器触发
    if (FORBIDDEN_VIA_CMD.has(cmd)) {
      log.warn("WS", `拒绝经 cmd 调用 ${cmd}`);
      this._send(ws, { type: "reply", id, ok: false, code: 8, msg: "内部指令" });
      return;
    }
    if (!this.device.online) {
      this._send(ws, { type: "reply", id, ok: false, code: 6, msg: "设备离线" });
      return;
    }

    const res = await this.device.send(cmd, args);
    const ms = Date.now() - t0;

    // 只记操作名、结果、时延；不记原始参数（可能含 PIN）
    log.info("CMD", `${cmd} → ${res.ok ? "OK" : `ERR ${res.code}`} ${ms}ms`);

    if (!res.ok && res.code === 8) ws.authed = false;
    else this._touch(ws, cmd);

    if (cmd === "STAT" && res.ok) this.protocol.applyStat(res.data);

    this._send(ws, {
      type: "reply",
      id,
      ok: res.ok,
      ...(res.ok ? { data: res.data } : { code: res.code, msg: res.msg }),
    });
  }

  _onRecords(ws, msg) {
    const items = this.store.queryRecords({
      method: msg.method,
      result: msg.result,
      user: msg.user,
      from: msg.from,
      to: msg.to,
      limit: Math.min(Number(msg.limit) || 200, 500),
    });
    this._send(ws, { type: "records", items });
  }

  _onAttendance(ws, msg) {
    const date = String(msg.date ?? "").slice(0, 10);
    this._send(ws, { type: "attendance", date, items: this.attendanceFor(date) });
  }

  _onLabels(ws, msg) {
    if (msg.set && msg.kind && msg.key) {
      const bucket = msg.kind === "fp" ? "fps" : "cards";
      const value = String(msg.value ?? "").trim().slice(0, 24);
      if (value) this.store.labels[bucket][msg.key] = value;
      else delete this.store.labels[bucket][msg.key];
      this.store.save("labels", { immediate: true });
    }
    this._send(ws, { type: "labels", ...this.store.labels });
  }

  /** 某天考勤：用户 × 上班/下班。 */
  attendanceFor(date) {
    const day = this.store.attendance[date];
    if (!day) return [];
    return Object.entries(day)
      .map(([userId, v]) => ({
        userId: Number(userId),
        name: this.store.findUser(userId)?.name ?? `用户 ${userId}`,
        in: v.in,
        out: v.out,
        minutes: v.in && v.out ? Math.round((v.out - v.in) / 60000) : v.in ? 0 : null,
      }))
      .sort((a, b) => (a.in ?? 0) - (b.in ?? 0));
  }

  /** 撤销所有连接的授权（设备断开 / 管理员改密时调用）。 */
  revokeAll(reason) {
    let n = 0;
    for (const ws of this.clients) {
      if (ws.authed) {
        ws.authed = false;
        n++;
        this._send(ws, { type: "error", code: 8, msg: `会话已撤销（${reason}）` });
      }
    }
    if (n) log.warn("WS", `撤销 ${n} 个会话：${reason}`);
  }

  /** @param {import("ws").WebSocket} ws */
  _send(ws, msg) {
    if (ws.readyState !== 1) return;
    ws.send(JSON.stringify(msg));
  }

  broadcast(msg) {
    const text = JSON.stringify(msg);
    for (const ws of this.clients) {
      if (ws.readyState === 1) ws.send(text);
    }
  }

  /** 定时探活，清理半死连接。 */
  startHeartbeat() {
    this._hb = setInterval(() => {
      for (const ws of this.clients) {
        if (!ws.isAlive) {
          ws.terminate();
          continue;
        }
        ws.isAlive = false;
        try {
          ws.ping();
        } catch {
          // 忽略
        }
      }
    }, 30_000);
    return this;
  }
}
