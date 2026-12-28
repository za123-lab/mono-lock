import { WS_PATH, adminPassword, pack, unpack } from "../../web/contract.mjs";
// 浏览器 ↔ 服务端：WebSocket JSON 消息（协议 v6 §7）。
//
// 本层是「浏览器能做什么」的唯一闸门，按 04 §7 要求：
//   - 校验 Origin / Host、消息大小、结构、速率；
//   - 授权绑定当前连接；登录签发内存会话令牌（TTL，仅成功管理动作滑动续期），
//     刷新或短暂重连可凭未过期令牌 resume；退出 / 过期 / 改密 / 设备断开立即撤销；
//   - 未登录不得拿记录、日志、用户、考勤、标签；
//   - 禁止经通用 cmd 调用 HELLO / AUTH / TIME / SYNC（这些只有网关内部能发）；
//   - 日志只记操作名、结果、时延、关联号，不记原始参数。

import { uid, user, userName } from "./frame.js";
import crypto from "node:crypto";
import { WebSocketServer } from "ws";
import { log, onLog, logHistory } from "./log.js";

/** 浏览器可经通用 cmd 转发的操作：全部要求已登录（04 §3「以下全部要求管理员授权」）。 */
const FORBIDDEN_VIA_CMD = new Set(["HELLO", "AUTH", "TIME", "SYNC"]);

/** 未登录也允许的 cmd：只有链路探测，用于页面显示在线状态。 */
const PRELOGIN_CMDS = new Set(["PING", "STAT"]);

/** 单条浏览器消息上限（04 §7）。 */
const MAX_WS_BYTES = 16 * 1024;

/** 改密旧口令复核的一次性授权有效期（短时，04 §7）。 */
const PWCHANGE_REAUTH_MS = 120_000;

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
    /** 本地维护恢复口令（仅回环）；未配置则维护恢复入口禁用。 */
    this.maintPassword = typeof cfg.maintPassword === "string" && cfg.maintPassword.length ? cfg.maintPassword : null;
    /** 每连接维护口令失败计数（防暴力）。 */
    this._maintFails = new WeakMap();
    /** 最近一次已发起的 CONFLICT 恢复标识 {gen, conflictAt}：拒绝同连接对同一冲突的重复点击。 */
    this._lastResolve = null;

    /** @type {WebSocketServer|null} 本机入口（兼容既有引用）。 */
    this.wss = null;
    /** @type {WebSocketServer[]} 本机 + 局域网全部监听器。 */
    this.wssList = [];
    this._inited = false;
    /** @type {Set<import("ws").WebSocket>} */
    this.clients = new Set();
    /**
     * 浏览器会话令牌 → { expiresAt }。仅存内存，服务端重启后自然失效。
     * 令牌只在同源 WS 的 auth/resume 消息中传输，日志绝不记录。
     * @type {Map<string, {expiresAt:number}>}
     */
    this.sessions = new Map();
    this._unsubLog = null;
    this._hb = null;

    /** 允许的 Origin：默认只允许同源（http(s)://当前 Host）。 */
    this.allowedOrigins = new Set(cfg.allowedOrigins ?? []);
    /** 局域网入口精确 HTTPS 来源（04 §7.1）。 */
    this.lanOrigins = new Set(cfg.lan?.origins ?? []);
  }

  /**
   * 一次性初始化：设备事件与日志订阅只注册一次，供多个监听器共用。
   * 不调用本方法时 attach() 会先补做，保持旧调用方式兼容。
   */
  init() {
    if (this._inited) return this;
    this._inited = true;

    // 日志只推给「当前已登录且会话仍有效」的本机连接；局域网不提供原始日志。
    this._unsubLog = onLog((entry) => {
      for (const ws of this.clients) {
        if (ws.entry === "lan") continue;
        if (ws.readyState !== 1 || !ws.authed) continue;
        if (!this._isSessionValid(ws)) {
          this._clearWsSession(ws);
          this._send(ws, { type: "error", code: 8, msg: "会话已过期，请重新登录" });
          continue;
        }
        this._send(ws, { type: "log", ...entry });
      }
    });

    this.device.on("state", (s) => this.broadcast({ type: "state", ...s }));
    this.device.on("event", (frame) => this.protocol.handleEvent(frame));
    this.device.on("hello", () => {
      log.info("WS", "设备握手完成");
      this.broadcast({ type: "state", ...this.device.state() });
    });

    // 设备断开 → 所有人的管理授权立即失效（04 §6.3）
    this.device.on("state", (s) => {
      if (!s.online) this.revokeAll("设备断开");
    });

    return this;
  }

  /**
   * 挂到一个 http/https server。可多次调用（本机 + 局域网），
   * 但设备事件订阅仅由 init() 注册一次，避免一条事件被重复入账。
   * @param {import("node:http").Server|import("node:https").Server} httpServer
   * @param {{kind?:"local"|"lan"}} [opts]
   */
  attach(httpServer, opts = {}) {
    this.init();
    const kind = opts.kind === "lan" ? "lan" : "local";
    const wss = new WebSocketServer({
      server: httpServer,
      path: WS_PATH,
      maxPayload: MAX_WS_BYTES,
      // 交给 _originAllowed 自行校验，便于给出统一的拒绝日志
      verifyClient: ({ origin, req }, cb) => {
        if (this._originAllowed(origin, req, kind)) return cb(true);
        log.error("WS", `拒绝${kind === "lan" ? "局域网" : ""}连接 origin=${origin ?? "(空)"}`);
        cb(false, 403, "origin not allowed");
      },
    });
    wss.on("connection", (ws, req) => this._onConnection(ws, req, kind));
    this.wssList.push(wss);
    if (kind === "local") this.wss = wss;
    return this;
  }

  stop() {
    this._unsubLog?.();
    clearInterval(this._hb);
    this.sessions.clear();
    for (const ws of this.clients) ws.close();
    for (const wss of this.wssList) wss.close();
    this.wssList = [];
    this.wss = null;
  }

  /**
   * 源检查：本机沿用同源/白名单；局域网仅接受精确 HTTPS Origin 与精确 Host（04 §7.1）。
   * @param {string|undefined} origin
   * @param {import("node:http").IncomingMessage} req
   * @param {"local"|"lan"} kind
   */
  _originAllowed(origin, req, kind = "local") {
    if (!this._hostAllowed(req, kind)) return false;
    if (kind === "lan") {
      if (!this.cfg.lan?.enabled) return false;
      if (!origin || origin === "null") return false;
      if (this._hasForwardedHeader(req)) return false;
      let o;
      try {
        o = new URL(origin);
      } catch {
        return false;
      }
      if (o.protocol !== "https:") return false;
      if (!this.lanOrigins.has(o.origin) || o.pathname !== "/" || o.search || o.hash) return false;
      const host = String(req.headers.host ?? "").toLowerCase();
      return o.host.toLowerCase() === host;
    }
    // 非浏览器客户端（自动化脚本、curl）不带 Origin，Host 已校验
    if (!origin) return true;
    if (this.allowedOrigins.has(origin)) return true;
    // 同源：Origin 的主机部分等于请求的 Host
    try {
      const o = new URL(origin);
      const host = String(req.headers.host ?? "").toLowerCase();
      return (o.protocol === "http:" || o.protocol === "https:") && o.host.toLowerCase() === host;
    } catch {
      return false;
    }
  }

  /** 局域网入口拒绝任何不受信任的转发头。 */
  _hasForwardedHeader(req) {
    for (const key of Object.keys(req.headers ?? {})) {
      const k = key.toLowerCase();
      if (k === "forwarded" || k.startsWith("x-forwarded-")) return true;
    }
    return false;
  }

  /** Host 校验：本机回环/显式主机；局域网精确等于 LAN_BIND:LAN_HTTPS_PORT。 */
  _hostAllowed(req, kind = "local") {
    const host = String(req.headers.host ?? "").toLowerCase();
    if (!host) return false;
    if (kind === "lan") {
      const lan = this.cfg.lan;
      if (!lan?.enabled || !lan.bind) return false;
      return host === `${String(lan.bind).toLowerCase()}:${lan.port}`;
    }
    const port = this.cfg.webPort;
    const allowed = new Set([
      `127.0.0.1:${port}`,
      `localhost:${port}`,
      `[::1]:${port}`,
    ]);
    const h = String(this.cfg.host ?? "").toLowerCase();
    if (h && h !== "0.0.0.0" && h !== "::") allowed.add(`${h}:${port}`);
    return allowed.has(host);
  }

  /**
   * @param {import("ws").WebSocket} ws
   * @param {import("node:http").IncomingMessage} req
   * @param {"local"|"lan"} kind
   */
  _onConnection(ws, req, kind = "local") {
    ws.entry = kind;
    ws.authed = false;
    ws.sessionToken = null;
    ws.session = null;
    ws.pwReauth = null;   /* 改密旧口令复核的一次性授权（04 §7），每连接独立 */
    ws.isAlive = true;
    ws.remote = `${req?.socket?.remoteAddress ?? "?"}`;
    ws.windowStart = Date.now();
    ws.windowCount = 0;

    ws.on("pong", () => {
      ws.isAlive = true;
    });
    this.clients.add(ws);
    log.info("WS", `浏览器接入 来自 ${ws.remote} 入口=${kind}（在线 ${this.clients.size}）`);

    this._send(ws, {
      type: "hello",
      entry: kind,
      capabilities: { logs: kind !== "lan", maintenance: kind !== "lan" },
      device: {
        online: this.device.online,
        ready: this.device.ready,
        synced: Boolean(this.device.synced),
        syncError: this.device.syncError ?? null,
      },
      protocol: { version: "6.0", lineBytes: 2048 },
      auth: { ttl: this.sessionMs, resume: true },
      serverTime: Date.now(),
    });

    ws.on("message", (raw) => this._onMessage(ws, raw));
    ws.on("close", () => {
      // 仅解除当前连接的绑定；令牌保留到过期，供页面刷新或短暂重连恢复
      ws.authed = false;
      ws.sessionToken = null;
      ws.session = null;
      ws.pwReauth = null;
      this.clients.delete(ws);
      log.info("WS", `浏览器断开（剩 ${this.clients.size}）`);
    });
    ws.on("error", () => {
      ws.authed = false;
      ws.sessionToken = null;
      ws.session = null;
      ws.pwReauth = null;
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

    // 局域网入口不提供原始日志与维护恢复（04 §7.1）：拒绝但不撤销当前会话。
    if (ws.entry === "lan") {
      if (msg.type === "logs") {
        this._send(ws, { type: "error", code: 7, msg: "局域网入口不提供原始日志" });
        return;
      }
      if (msg.type === "resolveConflict") {
        this._send(ws, { type: "conflictResult", ok: false, code: 8, msg: "维护恢复仅限本机" });
        return;
      }
    }

    // 4. 会话有效性：过期或设备断开后立即失效；未登录只放行白名单类型
    const openTypes = new Set(["login", "resume", "logout", "ping"]);
    const isPreloginCmd = msg.type === "cmd" && PRELOGIN_CMDS.has(String(msg.cmd ?? "").toUpperCase());
    // CONFLICT 维护恢复入口：允许在本机携带维护口令发起，授权校验在处理器内完成（非匿名）。
    const isRecovery = msg.type === "resolveConflict";
    if (ws.authed && !this._isSessionValid(ws)) {
      this._clearWsSession(ws);
      if (!openTypes.has(msg.type) && !isPreloginCmd && !isRecovery) {
        this._reject(ws, msg, 8, "会话已失效，请重新登录");
        return;
      }
    }
    if (!ws.authed && !openTypes.has(msg.type) && !isPreloginCmd && !isRecovery) {
      this._reject(ws, msg, 8, "未登录");
      return;
    }

    switch (msg.type) {
      case "login":
        return this._onLogin(ws, msg);
      case "reauthPassword":
        return this._onReauthPassword(ws, msg);
      case "resume":
        return this._onResume(ws, msg);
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
      case "alerts":
        return this._onAlerts(ws, msg);
      case "resolveConflict":
        return this._onResolveConflict(ws, msg);
      case "ping":
        return this._send(ws, { type: "pong", t: Date.now() });
      default:
        this._send(ws, { type: "error", code: 7, msg: `未知消息类型 ${msg.type}` });
    }
  }

  /** 登录：把 PIN 转成 AUTH 发往设备，OK 才授权当前连接（04 §7）。 */
  async _onLogin(ws, msg) {
    const pin = msg.password;
    if (!adminPassword(pin)) {
      this._send(ws, { type: "auth", ok: false, msg: "管理员口令需为 15～64 个字符" });
      return;
    }
    if (!this.device.online || !this.device.ready) {
      this._send(ws, { type: "auth", ok: false, code: 6, msg: "设备未就绪" });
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

    log.info("WS", "登录成功");
    if (ws.sessionToken) this._revokeWsToken(ws);
    const { token, session } = this._createSession();
    this._bindSession(ws, token, session);
    this._send(ws, {
      type: "auth",
      ok: true,
      token,
      expiresIn: this.sessionMs / 1000,
      expiresAt: session.expiresAt,
    });
    this._send(ws, { type: "state", ...this.device.state() });
    if (ws.entry !== "lan") this._send(ws, { type: "logs", items: logHistory() });
    this._send(ws, { type: "users", items: this.store.users });
  }

  /**
   * 改密前旧口令复核（04 §7）：在已登录的当前连接上以旧口令重新 AUTH，
   * 成功后仅在本连接签发短时、一次性、绑定连接/设备会话代次/当前管理会话的改密授权。
   * 不做常规登入、不换令牌、不撤销其它会话；SETAPW 时强制消费该授权。
   */
  async _onReauthPassword(ws, msg) {
    const pin = msg.password;
    if (!adminPassword(pin)) {
      this._send(ws, { type: "auth", ok: false, msg: "管理员口令需为 15～64 个字符" });
      return;
    }
    if (!this.device.online || !this.device.ready) {
      this._send(ws, { type: "auth", ok: false, code: 6, msg: "设备未就绪" });
      return;
    }
    if (!this._isSessionValid(ws)) {
      this._clearWsSession(ws);
      this._send(ws, { type: "auth", ok: false, code: 8, msg: "会话已失效，请重新登录" });
      return;
    }
    const gen = this.device.connGen;
    const sessionToken = ws.sessionToken;
    const session = ws.session;
    const res = await this.device.send("AUTH", [pin]);
    // 复核期间会话/链路变更则作废，不签发授权。
    if (ws.session !== session || ws.sessionToken !== sessionToken ||
        this.device.connGen !== gen || !this._isSessionValid(ws)) {
      this._clearWsSession(ws);
      this._send(ws, { type: "auth", ok: false, code: 8, msg: "会话或链路已变更，请重新登录" });
      return;
    }
    if (!res.ok) {
      log.warn("WS", `改密旧口令复核失败 code=${res.code}`);
      this._send(ws, { type: "auth", ok: false, code: res.code, msg: res.msg });
      return;
    }
    ws.pwReauth = { token: sessionToken, gen, expiresAt: Date.now() + PWCHANGE_REAUTH_MS, consumed: false };
    log.info("WS", "改密旧口令复核通过，签发一次性改密授权");
    this._send(ws, { type: "auth", ok: true, reauth: true });
  }

  /** 刷新页面或短暂重连：凭未过期的会话令牌恢复当前连接的授权。 */
  _onResume(ws, msg) {
    const token = typeof msg.token === "string" ? msg.token : "";
    if (!/^[A-Za-z0-9_-]{32,128}$/.test(token)) {
      this._send(ws, { type: "auth", ok: false, code: 8, msg: "会话已失效，请重新登录" });
      return;
    }
    const session = this.sessions.get(token);
    const now = Date.now();
    if (!session || now >= session.expiresAt) {
      if (session) this.sessions.delete(token);
      this._send(ws, { type: "auth", ok: false, code: 8, msg: "会话已失效，请重新登录" });
      return;
    }
    if (!this.device.online || !this.device.ready) {
      this._send(ws, { type: "auth", ok: false, code: 6, msg: "设备未就绪" });
      return;
    }
    if (ws.sessionToken && ws.sessionToken !== token) this._revokeWsToken(ws);
    this._bindSession(ws, token, session);
    log.info("WS", "会话已恢复");
    this._send(ws, {
      type: "auth",
      ok: true,
      resumed: true,
      token,
      expiresIn: Math.max(0, (session.expiresAt - now) / 1000),
      expiresAt: session.expiresAt,
    });
    this._send(ws, { type: "state", ...this.device.state() });
    if (ws.entry !== "lan") this._send(ws, { type: "logs", items: logHistory() });
    this._send(ws, { type: "users", items: this.store.users });
  }

  _onLogout(ws) {
    this._revokeWsToken(ws);
    this._send(ws, { type: "auth", ok: false, msg: "已退出" });
  }

  /** 创建 256 位随机会话令牌；不写入日志，也不落盘。 */
  _createSession() {
    const token = crypto.randomBytes(32).toString("base64url");
    const session = { expiresAt: Date.now() + this.sessionMs };
    this.sessions.set(token, session);
    return { token, session };
  }

  _bindSession(ws, token, session) {
    ws.authed = true;
    ws.sessionToken = token;
    ws.session = session;
    ws.authedAt = Date.now();
  }

  _clearWsSession(ws) {
    ws.authed = false;
    delete ws.authedAt;
    ws.sessionToken = null;
    ws.session = null;
    ws.pwReauth = null;
  }

  _revokeWsToken(ws) {
    if (ws.sessionToken && this.sessions.get(ws.sessionToken) === ws.session) {
      this.sessions.delete(ws.sessionToken);
    }
    this._clearWsSession(ws);
  }

  /** 会话是否仍有效（不发送提示）。滑动续期只由成功管理动作更新。 */
  _isSessionValid(ws) {
    if (!ws.authed) return false;
    if (!this.device.online || !this.device.ready) return false;
    const session = ws.sessionToken ? this.sessions.get(ws.sessionToken) : null;
    if (!session || session !== ws.session) return false;
    if (Date.now() >= session.expiresAt) {
      this.sessions.delete(ws.sessionToken);
      return false;
    }
    return true;
  }

  /** 授权是否仍然有效（管理动作入口，失效时提示重新登录）。 */
  _authValid(ws) {
    if (this._isSessionValid(ws)) return true;
    this._clearWsSession(ws);
    this._send(ws, { type: "error", code: 8, msg: "会话已失效，请重新登录" });
    return false;
  }

  /** 拒绝请求：cmd 同时收到 reply（结束网页等待）与 error（触发页面撤销/重登）。 */
  _reject(ws, msg, code, text) {
    if (msg?.type === "cmd" && Number.isSafeInteger(msg.id) && msg.id >= 1) {
      this._send(ws, { type: "reply", id: msg.id, ok: false, code, msg: text });
    }
    this._send(ws, { type: "error", code, msg: text });
  }

  /** 请求在途期间会话/链路已失效：同时结束该请求的等待并撤销本地授权。 */
  _staleReply(ws, id) {
    this._clearWsSession(ws);
    this._send(ws, { type: "reply", id, ok: false, code: 8, msg: "会话已失效，请重新登录" });
    this._send(ws, { type: "error", code: 8, msg: "会话已失效，请重新登录" });
  }

  /** 管理动作 → 续期。只读查询不续期（04 §6.3）。 */
  _touch(ws, cmd) {
    if (cmd === "PING" || cmd === "STAT") return;
    const session = ws.session;
    if (!session) return;
    const now = Date.now();
    session.expiresAt = now + this.sessionMs;
    ws.authedAt = now;
  }

  /**
   * 校验并原子消费当前连接的改密一次性授权（04 §7）。
   * 绑定：当前连接已登录且会话有效、会话令牌一致、设备会话代次未变、未过期、未消费。
   * 任一不满足即作废并返回 false；本函数在事件循环内同步执行，天然防并发重复提交。
   */
  _consumePwChangeAuth(ws) {
    const a = ws.pwReauth;
    if (!a || a.consumed) return false;
    if (Date.now() >= a.expiresAt) { ws.pwReauth = null; return false; }
    if (a.gen !== this.device.connGen) { ws.pwReauth = null; return false; }
    if (!ws.authed || !this._isSessionValid(ws) || ws.sessionToken !== a.token) {
      ws.pwReauth = null;
      return false;
    }
    a.consumed = true; // 原子消费：发送前先消费，失败/断线/重复提交均不得复用
    return true;
  }

  /** 通用指令转发：先按 04 §7 解码，再映射到设备请求。 */
  async _onCmd(ws, msg) {
    const id = msg.id ?? null;
    const cmd = String(msg.cmd ?? "").toUpperCase();
    let args;
    try {
      if (Object.hasOwn(msg, "args") || !Number.isSafeInteger(id) || id < 1) throw new TypeError();
      args = unpack("request", cmd, msg.payload, true);
    } catch {
      return this._send(ws, { type: "reply", id, ok: false, code: 7, msg: "PARAM" });
    }
    const t0 = Date.now();

    if (!/^[A-Z]{3,8}$/.test(cmd)) {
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
    const prelogin = PRELOGIN_CMDS.has(cmd);
    if (!prelogin && !this._isSessionValid(ws)) return this._staleReply(ws, id);

    // 改密强制旧口令复核：未持有效一次性授权则拒绝，绝不下发设备（04 §3/§7）。
    if (cmd === "SETAPW" && !this._consumePwChangeAuth(ws)) {
      log.warn("WS", "拒绝未复核（无有效一次性授权）的 SETAPW");
      this._send(ws, { type: "reply", id, ok: false, code: 8, msg: "改密前须复核当前口令" });
      this._send(ws, { type: "error", code: 8, msg: "改密前须复核当前口令" });
      return;
    }

    let userId;
    if (cmd === "USER" && args[0] === "ADD") {
      if (args.length !== 2 || !userName(args[1])) {
        return this._send(ws, { type: "reply", id, ok: false, code: 7, msg: "仅需提供有效姓名" });
      }
      const session = ws.session;
      try {
        userId = await this.store.reserveUserId();
      } catch (err) {
        log.error("STORE", err.message);
        return this._send(ws, { type: "reply", id, ok: false, code: 13, msg: "分配用户编号失败" });
      }
      if (ws.session !== session || !this._isSessionValid(ws)) {
        return this._staleReply(ws, id);
      }
      args.splice(1, 0, String(userId));
    }
    // 下发前记录会话与链路代号：等待设备回包期间若会话失效或设备重连，结果不得落地/续期。
    const gen = this.device.connGen;
    const activeSession = ws.session;
    const res = await this.device.send(cmd, args);
    const ms = Date.now() - t0;

    if (!prelogin && (ws.session !== activeSession || this.device.connGen !== gen || !this._isSessionValid(ws))) {
      log.warn("WS", `${cmd} 返回时会话或链路已变更，丢弃结果`);
      return this._staleReply(ws, id);
    }

    // 只记操作名、结果、时延；不记原始参数（可能含 PIN）
    log.info("CMD", `${cmd} → ${res.ok ? "OK" : `ERR ${res.code}`} ${ms}ms`);

    let sessionInfo = null;
    if (!res.ok && res.code === 8) {
      // 设备侧管理员授权已失效：所有浏览器会话一起撤销
      this.revokeAll("设备撤销授权");
    } else if (res.ok) {
      // 仅成功的管理动作续期；PING/STAT 与失败指令不续期
      if (cmd !== "PING" && cmd !== "STAT") {
        this._touch(ws, cmd);
        this.protocol.noteAdminAction(true);
      }
      if (ws.authed && ws.session) {
        const now = Date.now();
        sessionInfo = {
          expiresAt: ws.session.expiresAt,
          expiresIn: Math.max(0, (ws.session.expiresAt - now) / 1000),
        };
      }
      if (cmd === "STAT") this.protocol.applyStat(res.args);
      if (cmd === "USER" && ["ADD","DEL"].includes(args[0])) {
        const saved = await this._syncUserResult(args);
        if (!saved) {
          return this._send(ws, { type: "reply", id, ok: false, userId, code: 13,
            msg: "设备已修改，网关落盘失败，请核对用户表，勿重复提交" });
        }
      }
    }

    this._send(ws, {
      type: "reply",
      id,
      ok: res.ok,
      ...(res.ok ? { payload: res.payload, userId, ...(sessionInfo ?? {}) } : { code: res.code, msg: res.msg }),
    });

    // 管理员改密后撤销所有连接授权（含当前连接），页面需重新登录
    if (res.ok && cmd === "SETAPW") this.revokeAll("管理员改密");
  }

  /** USER 子操作成功后同步服务端缓存，并把最新用户列表推给已授权页面。 */
  async _syncUserResult(args) {
    const sub = args[0];
    if (sub === "ADD") {
      this.store.upsertUser(args[1], args[2]);
    } else if (sub === "DEL") {
      this.store.removeUser(args[1]);
      if (this.store.labels.users) delete this.store.labels.users[args[1]];
    }
    const results = await Promise.all([this.store.save("users"), this.store.save("labels")]);
    this.broadcast({ type: "users", items: this.store.users });
    return results.every(Boolean);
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

  /** 告警历史查询（需登录；04 §7 敏感数据不向未登录推送）。 */
  _onAlerts(ws, msg) {
    const items = this.store.queryAlerts({
      kind: msg.kind,
      status: msg.status,
      deviceId: msg.deviceId,
      from: msg.from,
      to: msg.to,
      limit: Math.min(Number(msg.limit) || 200, 500),
    });
    this._send(ws, { type: "alerts", items });
  }

  /**
   * CONFLICT 人工恢复受控入口（P0-1 整改）。
   * 授权（两者其一，绝不匿名）：
   *   a) 已登录且会话有效的管理员；
   *   b) 本地维护口令（仅回环、独立于设备 AUTH）——用于设备未就绪、无法走常规登录的缺口场景。
   * 仍必须：显式 confirm=true、设备当前确为 CONFLICT 缺口；否则拒绝。浏览器始终不能经 cmd 直接发 SYNC。
   * 仅“发起”从 0 重拉；是否就绪由回放完成 + STAT 校准决定（失败/超时/断线不置 ready）。
   */
  _onResolveConflict(ws, msg) {
    if (ws.entry === "lan") {
      this._send(ws, { type: "conflictResult", ok: false, code: 8, msg: "维护恢复仅限本机" });
      return;
    }
    if (msg.confirm !== true) {
      this._send(ws, { type: "conflictResult", ok: false, code: 7, msg: "缺少 confirm" });
      return;
    }
    const sessionOk = Boolean(ws.authed) && this._isSessionValid(ws);
    const maintOk = !sessionOk && this._checkMaintAuth(ws, msg.password);
    if (!sessionOk && !maintOk) {
      if (typeof msg.password === "string") this._noteMaintFail(ws);
      log.warn("WS", "CONFLICT 恢复被拒绝：未授权");
      this._send(ws, { type: "conflictResult", ok: false, code: 8, msg: "未授权（需管理员会话或本地维护口令）" });
      return;
    }
    // 连接代次 + 本次冲突标识校验：拒绝同连接对同一未解决冲突的重复点击（docs/42 §3.A）。
    const gen = this.device.connGen;
    const conflictAt = this.device.lastConflictAt ?? null;
    if (this._lastResolve && this._lastResolve.gen === gen && this._lastResolve.conflictAt === conflictAt &&
        !this.device.ready) {
      this._send(ws, { type: "conflictResult", ok: false, code: 1, msg: "同一冲突已在恢复中，请勿重复提交" });
      return;
    }
    if (this.device.syncError !== "CONFLICT") {
      this._send(ws, { type: "conflictResult", ok: false, code: 1, msg: "当前无记录缺口" });
      return;
    }
    const gap = { afterId: this.device.lastConflictAfter ?? null, at: this.device.lastConflictAt ?? null };
    const mode = sessionOk ? "admin" : "maintenance";
    const started = this.device.resyncFromZero();
    if (started) this._lastResolve = { gen, conflictAt };
    log.warn("WS", `CONFLICT 恢复（${mode}）：${started ? "已发起从 0 重拉" : "设备未就绪"} 缺口=${JSON.stringify(gap)}`);
    this._send(ws, {
      type: "conflictResult", ok: started, mode, gap,
      ...(started ? { msg: "已发起从 0 重拉，等待回放与 STAT 校准" } : { code: 6, msg: "设备未就绪" }),
    });
  }

  /** 维护口令校验：仅回环 + 常量时间比较；未配置维护口令时恒 false。 */
  _checkMaintAuth(ws, password) {
    if (!this.maintPassword) return false;
    if (!this._isLoopback(ws?.remote)) return false;
    if (typeof password !== "string" || password.length === 0) return false;
    const a = Buffer.from(password, "utf8");
    const b = Buffer.from(this.maintPassword, "utf8");
    if (a.length !== b.length) return false;
    try { return crypto.timingSafeEqual(a, b); } catch { return false; }
  }

  _isLoopback(remote) {
    const r = String(remote ?? "");
    return r === "127.0.0.1" || r === "::1" || r === "::ffff:127.0.0.1" || r === "localhost" || r.startsWith("127.");
  }

  /** 维护口令失败计数：达阈值断开连接，防暴力猜测。 */
  _noteMaintFail(ws) {
    const n = (this._maintFails.get(ws) ?? 0) + 1;
    this._maintFails.set(ws, n);
    if (n >= 5) {
      log.warn("WS", "维护口令失败次数过多，断开连接");
      try { ws.close(1008, "maint auth failed"); } catch { /* 已断开 */ }
    }
  }

  _onAttendance(ws, msg) {
    const date = String(msg.date ?? "").slice(0, 10);
    this._send(ws, { type: "attendance", date, items: this.attendanceFor(date) });
  }

  _onLabels(ws, msg) {
    if (msg.set && msg.kind && msg.key != null) {
      const kind = String(msg.kind).toLowerCase();
      const bucket =
        kind === "fp" || kind === "fps" ? "fps" :
        kind === "user" || kind === "users" ? "users" :
        kind === "card" || kind === "cards" ? "cards" : null;
      const key = String(msg.key);
      const keyOk =
        bucket === "fps" ? /^\d{1,3}$/.test(key) :
        bucket === "cards" ? uid.test(key) :
        bucket === "users" ? user(key) && this.store.findUser(key) : false;
      if (bucket && keyOk) {
        this.store.labels[bucket] ??= {};
        const value = String(msg.value ?? "").trim().slice(0, 24);
        if (value) {
          this.store.labels[bucket][key] = value;
        } else {
          delete this.store.labels[bucket][key];
        }
        this.store.save("labels");
      }
    }
    this.broadcast({ type: "labels", ...this.store.labels });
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

  /** 撤销所有连接的授权与令牌（设备断开 / 管理员改密时调用）。 */
  revokeAll(reason) {
    let n = 0;
    this.sessions.clear();
    for (const ws of this.clients) {
      if (ws.authed || ws.sessionToken) {
        const wasAuthed = ws.authed;
        this._clearWsSession(ws);
        if (wasAuthed) {
          n++;
          this._send(ws, { type: "error", code: 8, msg: `会话已撤销（${reason}）` });
        }
      }
    }
    if (n) log.warn("WS", `撤销 ${n} 个会话：${reason}`);
  }

  /** @param {import("ws").WebSocket} ws */
  _send(ws, msg) {
    if (ws.readyState !== 1) return;
    ws.send(JSON.stringify(msg));
  }

  /**
   * 广播给已授权且会话有效的连接。
   * state 的在线/就绪摘要额外发给未登录连接（登录页需要判断能否登录），
   * 其余记录、事件、用户、日志等敏感消息一律不向未登录连接推送。
   */
  broadcast(msg) {
    if (msg.type === "event") {
      const { args, ...rest } = msg;
      msg = { ...rest, payload: pack("event", msg.name, args) };
    }
    const text = JSON.stringify(msg);
    const isState = msg.type === "state";
    const publicText = isState
      ? JSON.stringify({
        type: "state",
        online: Boolean(msg.online),
        ready: Boolean(msg.ready),
        synced: Boolean(msg.synced),
        syncError: msg.syncError ?? null,
        // 缺口诊断（docs/42 §3.C）：未登录登录页也显示失败起点/时间/待新事件，不含敏感数据。
        conflict: msg.conflict ?? null,
        recovering: Boolean(msg.recovering),
      })
      : null;
    for (const ws of this.clients) {
      if (ws.readyState !== 1) continue;
      if (ws.authed) {
        if (this._isSessionValid(ws)) {
          ws.send(text);
          continue;
        }
        this._clearWsSession(ws);
        this._send(ws, { type: "error", code: 8, msg: "会话已过期，请重新登录" });
      }
      if (publicText) ws.send(publicText);
    }
  }

  /** 定时探活，清理半死连接与过期会话令牌。 */
  startHeartbeat() {
    this._hb = setInterval(() => {
      const now = Date.now();
      for (const [token, session] of this.sessions) {
        if (now >= session.expiresAt) this.sessions.delete(token);
      }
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
