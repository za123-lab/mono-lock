import { randomBytes } from "node:crypto";
import { adminPassword, lockPinValid } from "../../web/contract.mjs";
// --mock 虚拟门锁（01 §7.1：不带板子也能演示网页）。
//
// 按协议 v6 原生接入：自己开 TCP 客户端连回 127.0.0.1:4001，
// 用 RFC 7464 记录（0x1E + JSON 数组 + 0x0A）收发。
// 走的是和真板子完全相同的服务端代码路径，因此能真正验证协议实现。
//
// 与真机的差别只在：不启用 TLS、身份是 mock-01、初始数据是演示数据。

import net from "node:net";
import { LineSplitter, decode, encode } from "./frame.js";
import { log } from "./log.js";

/** 设备身份：必须与服务端配置的 deviceId 一致，否则握手会被断开。 */
const DEVICE_ID = "mock-01";
const FW_DEFAULT = "1.0.0-mock-p12";

/** 协议 §3 容量上限（项目预算，非实测）。 */
const MAX_CARDS = 256;
const MAX_TEMPS = 32;

/** 设备侧持久状态（内存）。 */
class MockState {
  constructor() {
    /** 已存在的普通用户密码（fixture：存在未绑定普通 PIN）。 */
    this.userPin = "246810";
    /** 单一用户密码当前关联的用户（null 表示未关联，密码开锁不计个人考勤）。 */
    this.userPinUser = null;
    this.adminPassword = null;
    /** @type {{uid:string,user:string|null}[]} 按当前列表顺序，index 即协议里的 index */
    this.cards = [
      { uid: "1A2B3C4D", user: null },
      { uid: "5E6F7A8B", user: null },
    ];
    /** @type {{page:string,user:string|null}[]} 指纹模板，page 是模块内真实 pageID */
    this.fps = [{ page: "3", user: null }];
    /** @type {Map<string,{name:string,enabled:boolean}>} 用户表，启动时可从网关恢复 */
    this.users = new Map();
    /** 已用过的编号永不复用（删除后仍保留），ADD 重号/复用一律 10。 */
    this.usedIds = new Set();
    /** @type {Map<string,{pin:string,expire:number,maxUses:number,left:number,created:number}>} ref → 临时项 */
    this.temps = new Map();

    this.state = 0; // S_IDLE
    this.authed = false;
    this.authedAt = 0;
    this.adminFails = 0;
    this.adminLockUntil = 0;
    this.localFails = 0;
    this.peek = false;
    this.synced = true; // mock 视为已对时
    this.lockoutUntil = 0;

    /** 录入进行中：{kind:"card"|"fp", user?:string} */
    this.pending = null;
    /** 请求号 → {reqArgs, kind, data|code}，用于同号去重与 CONFLICT 检测（协议 §6.1） */
    this.replyCache = new Map();
    /** 当前连接已接受的最大服务端请求号；淘汰后的旧号不得重新执行 */
    this.maxReqSeq = 0;
    /** 当前请求参数，供 _reply/_error 写入缓存 */
    this.reqArgs = [];
    /** 事件 id：严格递增、允许跳号、掉电不复用 */
    this.eventId = 0;
    /** 滚动事件窗口，用于 SYNC 回放（协议 §6.5/§6.6） */
    this.events = [];
    /** 已从窗口淘汰的最大事件号，用于判断游标缺口 */
    this.evictedThrough = 0;
  }
}

const EVENT_WINDOW = 512;

export class MockDevice {
  /** @param {{tcpPort:number}} cfg */
  constructor(cfg) {
    this.cfg = cfg;
    // 固件标识决定长码能力：默认声明 -p12（支持 6～12 位）；可用 MOCK_FW / cfg.mockFw 演示旧固件仅 6 位。
    this.fw = String(cfg.mockFw ?? process.env.MOCK_FW ?? FW_DEFAULT).trim() || FW_DEFAULT;
    /** 模拟未实现人员管理（USER 15）的旧固件，用于验证页面不得本地假成功。 */
    this.userUnsupported = Boolean(cfg.mockUserUnsupported) || process.env.MOCK_USER_UNSUPPORTED === "1";
    this.st = new MockState();
    const password = cfg.mockPassword ?? process.env.MOCK_ADMIN_PASSWORD;
    if (!adminPassword(password)) throw new Error("模拟器缺少有效管理口令");
    this.st.adminPassword = password;
    this.socket = null;
    this.splitter = new LineSplitter();
    /** 服务端请求号 → 上次应答（同号不同内容回 CONFLICT） */
    this.timers = new Set();
    this.scriptTimer = null;
    this.retryMs = 1000;
    this.stopped = false;
  }

  async start() {
    this.stopped = false;
    await this._connect();
    if (this.cfg.scripted) this._startScripted();
    return this;
  }

  stop() {
    this.stopped = true;
    for (const t of this.timers) clearTimeout(t);
    this.timers.clear();
    clearInterval(this.scriptTimer);
    this.socket?.destroy();
  }

  _later(fn, ms) {
    const t = setTimeout(() => {
      this.timers.delete(t);
      fn();
    }, ms);
    this.timers.add(t);
  }

  _connect() {
    return new Promise((resolve) => {
      const sock = net.createConnection({ port: this.cfg.tcpPort, host: "127.0.0.1" });
      this.socket = sock;
      this.splitter.reset();

      sock.on("connect", () => {
        // 每连接请求号独立编号：新连接清空上一连接的请求缓存与旧号游标
        this.helloAccepted = this.replayStarted = false;
        this.st.authed = false;
        this.st.replyCache.clear();
        this.st.maxReqSeq = 0;
        this.st.reqArgs = [];
        log.info("MOCK", "虚拟门锁已连上服务端，发送 HELLO");
        this._send("request", "HELLO", [DEVICE_ID, this.fw], 1);
        resolve();
      });
      sock.on("data", (chunk) => {
        const { lines } = this.splitter.push(chunk);
        for (const line of lines) {
          const f = decode(line);
          if (!f) {
            log.warn("MOCK", "收到非法记录");
            continue;
          }
          log.debug("MOCK", `← ${f.kind} ${f.cmd}`);
          try {
            this._handle(f);
          } catch (e) {
            // 单条请求异常不能打断整条链路，否则演示时表现为“页面全无响应”
            log.error("MOCK", `处理 ${f.cmd} 异常：${e.stack ?? e.message}`);
          }
        }
      });
      sock.on("error", (e) => log.warn("MOCK", `连接错误：${e.message}`));
      sock.on("close", () => {
        if (this.stopped) return;
        const wait = Math.min(30000, Math.round(this.retryMs * (1 + Math.random() * 0.2)));
        this.retryMs = Math.min(30000, this.retryMs * 2);
        log.warn("MOCK", "与服务端断开，等待重连");
        this._later(() => this._connect(), wait);
      });
    });
  }

  /** 发一条记录。失败（超长）只记日志，不打断演示。 */
  _send(kind, op, args = [], id = 0, ts) {
    try {
      const seq = id || this._nextRequestId();
      const wire = encode(seq, kind, op, args, ts);
      const sock = this.socket;
      if (!sock || sock.destroyed || !sock.writable) {
        log.warn("MOCK", `socket 不可写，丢弃 ${kind} ${op}`);
        return 0;
      }
      sock.write(wire);
      log.debug("MOCK", `→ ${kind} ${op}`);
      return seq;
    } catch (e) {
      log.error("MOCK", `发 ${op} 失败：${e.message}`);
      return 0;
    }
  }

  _nextRequestId() {
    this._rid = (this._rid ?? 1000) + 1;
    return this._rid;
  }

  /** 设备主动事件：id 严格递增，带 UTC 毫秒时间戳，并进入滚动回放窗口。 */
  _event(op, args) {
    const id = ++this.st.eventId;
    const ts = Date.now();
    this.st.events.push({ id, op, args: [...args], ts });
    if (this.st.events.length > EVENT_WINDOW) {
      const dropped = this.st.events.shift();
      this.st.evictedThrough = Math.max(this.st.evictedThrough, dropped.id);
    }
    if (this.replayStarted) this._send("event", op, args, id, ts);
    log.debug("MOCK", `EVT ${op}`);
  }

  _setState(n) {
    if (this.st.state === n) return;
    this.st.state = n;
    this._event("STATE", [String(n)]);
    if (n === 4) this._later(() => this._setState(0), 5000);
    if (n === 5) this._later(() => { if (this.st.state === 5) this._setState(0); }, 2000);
    if (n === 8) this._later(() => {
      this.st.lockoutUntil = 0;
      this._setState(0);
    }, 60_000);
  }

  _reply(seq, op, args) {
    if (this.st.authed && !["PING", "STAT", "SYNC", "TIME"].includes(op)) this.st.authedAt = Date.now();
    // 同号去重：缓存原应答供重发回放
    const key = `${seq}|${op}`;
    this.st.replyCache.set(key, { reqArgs: [...this.st.reqArgs], kind: "reply", data: [...args] });
    if (this.st.replyCache.size > 16) {
      this.st.replyCache.delete(this.st.replyCache.keys().next().value);
    }
    this._send("reply", op, args, seq);
  }

  _error(seq, op, code) {
    const key = `${seq}|${op}`;
    this.st.replyCache.set(key, { reqArgs: [...this.st.reqArgs], kind: "error", code });
    if (this.st.replyCache.size > 16) {
      this.st.replyCache.delete(this.st.replyCache.keys().next().value);
    }
    this._send("error", op, [String(code)], seq);
  }

  /** 发送 SYNC 待回放事件（按 id 升序）。 */
  _sendSyncEvents(after) {
    const pending = this.st.events
      .filter((e) => e.id > after)
      .sort((a, b) => a.id - b.id);
    for (const e of pending) this._send("event", e.op, e.args, e.id, e.ts);
    return pending.length;
  }

  /** 用户输入 PIN 后的解锁判定（本地键盘流程，演示用；对齐固件 6～12 位与防窥顺序）。 */
  submitLocalPin(pin) {
    const st = this.st;
    if (st.state !== 0) return;
    if (st.lockoutUntil > Date.now()) return;
    const pwd = String(pin);
    const nowMs = Date.now();

    // 输入先校验：ASCII 数字 1～16 位（16 为防窥混串总长上限）。
    if (/^[0-9]{1,16}$/.test(pwd)) {
      // 1) 普通码精确匹配（不依赖临时码时钟）
      if (st.userPin && pwd === st.userPin) {
        if (st.userPinUser) {
          const u = st.users.get(st.userPinUser);
          if (!u || !u.enabled) return this._localDeny();
        }
        return this._unlock("P", st.userPinUser ? [st.userPinUser] : []);
      }
      // 2) 临时码精确匹配（按各自实际长度）；已识别但失效/耗尽/未对时直接拒绝，不回退防窥
      const matches = [...st.temps.entries()].filter(([, t]) => t.pin === pwd);
      const active = matches.find(([, t]) =>
        st.synced && t.expire * 1000 > nowMs && (t.maxUses === 0 || t.left > 0));
      if (active) {
        const [ref, t] = active;
        if (t.maxUses !== 0) {
          t.left -= 1;
          st.temps.set(ref, t);
        }
        return this._unlock("T");
      }
      if (matches.length) return this._localDeny();
      // 3) 防窥默认关；仅开启且输入长于普通码真实长度（且 ≤16）时按真实长度滑窗匹配
      if (st.userPin && st.peek && pwd.length > st.userPin.length && pwd.includes(st.userPin)) {
        if (st.userPinUser) {
          const u = st.users.get(st.userPinUser);
          if (!u || !u.enabled) return this._localDeny();
        }
        return this._unlock("P", st.userPinUser ? [st.userPinUser] : []);
      }
    }
    return this._localDeny();
  }

  _localDeny() {
    const st = this.st;
    st.localFails += 1;
    this._setState(5);
    this._later(() => this._event("DENY", ["P", "--"]), 100);
    if (st.localFails >= 5) {
      st.localFails = 0;
      st.lockoutUntil = Date.now() + 60_000;
      this._setState(8);
    }
  }

  _unlock(method, extra) {
    this.st.localFails = 0;
    this._setState(4);
    this._later(() => this._event("UNLOCK", [method, ...(extra ?? [])]), 120);
  }

  /** 处理服务端发来的 request。 */
  _handle(f) {
    const st = this.st;

    if (!this.helloAccepted) {
      if (f.kind !== "reply" || f.cmd !== "HELLO" || f.seq !== 1) return this.socket.destroy();
      this.helloAccepted = true;
      this.retryMs = 1000;
      log.info("MOCK", "HELLO 已确认，虚拟门锁就绪");
      return;
    }
    if (f.kind !== "request") return;

    const { seq, cmd, args } = f;
    if (cmd === "HELLO") return this.socket.destroy();
    if (!this.replayStarted && !["PING", "STAT", "SYNC", "TIME"].includes(cmd)) {
      return this._error(seq, cmd, 1);
    }

    // 同号同指令 → 回放原结果，不重执行（协议 §6.1）
    const cached = st.replyCache.get(`${seq}|${cmd}`);
    if (cached) {
      if (JSON.stringify(cached.reqArgs) !== JSON.stringify(args)) {
        this._send("error", cmd, ["10"], seq);
        log.debug("MOCK", `重复请求 ${seq} ${cmd} 参数不一致 → CONFLICT`);
        return;
      }
      if (cached.kind === "error") this._send("error", cmd, [String(cached.code)], seq);
      else this._send("reply", cmd, cached.data, seq);
      if (cmd === "SYNC" && cached.kind === "reply") this._sendSyncEvents(Number(args[0]));
      log.debug("MOCK", `重复请求 ${seq} ${cmd} → 回放`);
      return;
    }
    // 已淘汰或乱序的旧号不得重新执行
    if (seq <= st.maxReqSeq) {
      this._send("error", cmd, ["10"], seq);
      log.debug("MOCK", `过期请求号 ${seq} ${cmd} → CONFLICT`);
      return;
    }
    st.maxReqSeq = seq;
    st.reqArgs = [...args];

    // 权限门（04 §3）：
    //   PING/STAT 免授权；
    //   TIME/SYNC 是服务端内部指令，由已认证服务端发出，不经管理员授权门；
    //   AUTH 本身就是"取得授权"的指令，绝不能要求已授权（否则永久死锁）；
    //   其余全部要求已 AUTH。
    const NO_AUTH_GATE = ["PING", "STAT", "TIME", "SYNC", "AUTH"];
    const needAuth = !NO_AUTH_GATE.includes(cmd);
    if ((needAuth || cmd === "AUTH") && st.adminLockUntil > Date.now()) return this._error(seq, cmd, 11);
    if (needAuth) {
      if (!st.authed || Date.now() - st.authedAt > 300_000) {
        st.authed = false;
        return this._error(seq, cmd, 8);
      }
      // 录入期间只接受 PING/STAT（协议 §3）
      if (st.state === 6 || st.state === 7) {
        return this._error(seq, cmd, 1);
      }
    }

    switch (cmd) {
      case "PING":
        return this._reply(seq, "PING", []);

      case "STAT":
        return this._reply(seq, "STAT", [String(st.state), String(st.cards.length), String(st.fps.length)]);

      case "AUTH": {
        if (args[0] === st.adminPassword) {
          st.authed = true;
          st.authedAt = Date.now();
          st.adminFails = 0;
          return this._reply(seq, "AUTH", []);
        }
        st.adminFails += 1;
        if (st.adminFails >= 5) {
          st.adminLockUntil = Date.now() + 300_000;
          st.adminFails = 0;
          return this._error(seq, "AUTH", 11);
        }
        return this._error(seq, "AUTH", 8);
      }

      case "TIME":
        st.synced = true;
        return this._reply(seq, "TIME", []);

      case "SYNC": {
        const after = Number(args[0]);
        if (!Number.isSafeInteger(after) || after < 0) return this._error(seq, "SYNC", 7);
        // 服务端游标领先 mock（例如 mock 重启复用数据目录）：延续编号，不回放旧事件
        if (after > st.eventId) {
          this.replayStarted = true;
          st.eventId = after;
          return this._reply(seq, "SYNC", ["0"]);
        }
        // 窗口已覆盖不到 afterId 之后的事件：报告缺口，禁止假装补传成功
        if (after > 0 && st.evictedThrough > 0 && after < st.evictedThrough) {
          return this._error(seq, "SYNC", 10);
        }
        this.replayStarted = true;
        const count = st.events.filter((e) => e.id > after).length;
        this._reply(seq, "SYNC", [String(count)]);
        this._sendSyncEvents(after);
        return;
      }

      case "UNLOCK":
        if (st.state !== 0) return this._error(seq, "UNLOCK", 1);
        this._unlock("U");
        return this._reply(seq, "UNLOCK", []);

      case "SETPW": {
        const [newPin, user] = args;
        if (!lockPinValid(newPin ?? "")) return this._error(seq, "SETPW", 7);
        if (user !== undefined && !st.users.has(user)) return this._error(seq, "SETPW", 13);
        if (user !== undefined && !st.users.get(user).enabled) return this._error(seq, "SETPW", 10);
        // 反向冲突（docs/42 §2）：与同长有效临时码同值，或仍保存更长有效临时码（无法排除包含）→ 10
        const activeTemps = [...st.temps.values()].filter(t =>
          t.expire * 1000 > Date.now() && (!t.maxUses || t.left));
        if (activeTemps.some(t => t.pin === newPin || t.pin.length > newPin.length)) {
          return this._error(seq, "SETPW", 10);
        }
        st.userPin = newPin;
        st.userPinUser = user ?? null;
        return this._reply(seq, "SETPW", []);
      }

      case "PWINFO":
        return this._reply(seq, "PWINFO", [st.userPinUser ?? "--"]);

      case "SETAPW":
        if (!adminPassword(args[0])) return this._error(seq, "SETAPW", 7);
        st.adminPassword = args[0];
        // 改密后撤销所有授权（协议 §3）
        st.authed = false;
        return this._reply(seq, "SETAPW", []);

      case "CARDS":
        return this._reply(seq, "CARDS", [String(st.cards.length)]);

      case "CARDLIST": {
        const offset = Number(args[0] ?? 0);
        const rows = st.cards.slice(offset, offset + 32).map(c => c.uid + "," + (c.user ?? "--"));
        return this._reply(seq, cmd, rows);
      }

      case "CARD": {
        const i = Number(args[0]);
        if (!Number.isInteger(i) || i < 0 || i >= st.cards.length) return this._error(seq, "CARD", 4);
        return this._reply(seq, "CARD", [st.cards[i].uid, st.cards[i].user ?? "--"]);
      }

      case "CARDBIND": {
        const [uid, user] = args;
        const card = st.cards.find(item => item.uid === uid);
        if (!card) return this._error(seq, "CARDBIND", 4);
        // 停用人员的绑定不能被解绑或改绑（否则会把被禁凭据变为可用，docs/04 §3.1）。
        if (card.user && !st.users.has(card.user)) return this._error(seq, "CARDBIND", 10);
        if (card.user && !st.users.get(card.user).enabled) return this._error(seq, "CARDBIND", 10);
        if (user === "--") {
          card.user = null;
          return this._reply(seq, "CARDBIND", []);
        }
        const target = st.users.get(user);
        if (!target) return this._error(seq, "CARDBIND", 13);
        if (!target.enabled) return this._error(seq, "CARDBIND", 10);
        card.user = user;
        return this._reply(seq, "CARDBIND", []);
      }

      case "CARDADD": {
        if (st.state !== 0) return this._error(seq, "CARDADD", 1);
        if (st.cards.length >= MAX_CARDS) return this._error(seq, "CARDADD", 3);
        const user = args[0];
        if (user && !st.users.has(user)) return this._error(seq, "CARDADD", 13);
        if (user && !st.users.get(user).enabled) return this._error(seq, "CARDADD", 10);
        this._setState(6);
        st.pending = { kind: "card", user };
        // 3 秒后模拟一次刷卡
        this._later(() => {
          st.pending = null;
          const uid = Array.from({ length: 8 }, () => "0123456789ABCDEF"[Math.floor(Math.random() * 16)]).join("");
          if (st.cards.some(card => card.uid === uid)) {
            this._event("CARDADD", ["FAIL", "10"]);
            this._setState(0);
            return;
          }
          st.cards.push({ uid, user: st.users.has(user) ? user : null });
          this._event("CARDADD", ["OK", uid]);
          this._setState(0);
        }, 3000);
        return this._reply(seq, "CARDADD", ["WAIT"]);
      }

      case "CARDDEL": {
        const i = st.cards.findIndex(card => card.uid === args[0]);
        if (!Number.isInteger(i) || i < 0 || i >= st.cards.length) return this._error(seq, "CARDDEL", 4);
        st.cards.splice(i, 1);
        return this._reply(seq, "CARDDEL", []);
      }

      case "CARDCLR":
        st.cards = [];
        return this._reply(seq, "CARDCLR", []);

      case "FPCNT":
        return this._reply(seq, "FPCNT", [String(st.fps.length)]);

      case "FPLIST": {
        // 真实 pageID 列表（04 §3）：按 page 升序，未绑定用户记 "--"，最多 20 组
        const list = [...st.fps]
          .sort((a, b) => Number(a.page) - Number(b.page))
          .filter(f => !args.length || Number(f.page) > Number(args[0]))
          .slice(0, 20)
          .map((f) => `${f.page},${f.user ?? "--"}`);
        return this._reply(seq, "FPLIST", list);
      }

      case "FPADD": {
        if (st.fps.length >= 1000) return this._error(seq, "FPADD", 5);
        if (st.state !== 0) return this._error(seq, "FPADD", 1);
        this._setState(7);
        st.pending = { kind: "fp" };
        this._later(() => {
          st.pending = null;
          // 模拟模块分配的 pageID：取未占用的最小可用值
          const used = new Set(st.fps.map((f) => f.page));
          let page = 0;
          while (used.has(String(page))) page++;
          st.fps.push({ page: String(page), user: null });
          this._event("FPADD", ["OK", String(page)]);
          this._setState(0);
        }, 4000);
        return this._reply(seq, "FPADD", ["WAIT"]);
      }

      case "FPDEL": {
        const page = String(args[0]);
        const i = st.fps.findIndex((f) => f.page === page);
        if (i < 0) return this._error(seq, "FPDEL", 5);
        st.fps.splice(i, 1);
        return this._reply(seq, "FPDEL", []);
      }

      case "FPCLR":
        st.fps = [];
        return this._reply(seq, "FPCLR", []);

      case "FPBIND": {
        const [page, user] = args;
        const fp = st.fps.find((f) => f.page === page);
        if (!fp) return this._error(seq, "FPBIND", 5);
        if (fp.user && !st.users.has(fp.user)) return this._error(seq, "FPBIND", 10);
        if (fp.user && !st.users.get(fp.user).enabled) return this._error(seq, "FPBIND", 10);
        if (user === "--") {
          fp.user = null;
          return this._reply(seq, "FPBIND", []);
        }
        const target = st.users.get(user);
        if (!target) return this._error(seq, "FPBIND", 13);
        if (!target.enabled) return this._error(seq, "FPBIND", 10);
        fp.user = user;
        return this._reply(seq, "FPBIND", []);
      }

      case "PINBIND": {
        if (!st.userPin) return this._error(seq, "PINBIND", 13);
        const user = args[0];
        if (st.userPinUser && !st.users.has(st.userPinUser)) return this._error(seq, "PINBIND", 10);
        if (st.userPinUser && !st.users.get(st.userPinUser).enabled) return this._error(seq, "PINBIND", 10);
        if (user === "--") {
          st.userPinUser = null;
          return this._reply(seq, "PINBIND", []);
        }
        const target = st.users.get(user);
        if (!target) return this._error(seq, "PINBIND", 13);
        if (!target.enabled) return this._error(seq, "PINBIND", 10);
        st.userPinUser = user;
        return this._reply(seq, "PINBIND", []);
      }

      case "USER": {
        // 旧固件无人员管理：统一 15（UNSUPPORTED），不得退化成网页本地新增。
        if (this.userUnsupported) return this._error(seq, "USER", 15);
        const sub = args[0];
        if (sub === "ADD") {
          const [, id, name] = args;
          if (st.users.has(id) || st.usedIds.has(id)) return this._error(seq, "USER", 10);
          st.users.set(id, { name, enabled: true });
          st.usedIds.add(id);
          return this._reply(seq, "USER", []);
        }
        if (sub === "LIST") return this._reply(seq, "USER", [String(st.users.size)]);
        if (sub === "NEXT") {
          const after = args.length > 1 ? Number(args[1]) : 0;
          const next = [...st.users.entries()]
            .map(([id, u]) => ({ id: Number(id), ...u }))
            .sort((a, b) => a.id - b.id)
            .find((u) => u.id > after);
          if (!next) return this._reply(seq, "USER", []);
          return this._reply(seq, "USER", [String(next.id), next.name, next.enabled ? "1" : "0"]);
        }
        if (sub === "RENAME") {
          const [, id, name] = args;
          const u = st.users.get(id);
          if (!u) return this._error(seq, "USER", 13);
          u.name = name;
          return this._reply(seq, "USER", []);
        }
        if (sub === "SET_ENABLED") {
          const [, id, flag] = args;
          const u = st.users.get(id);
          if (!u) return this._error(seq, "USER", 13);
          u.enabled = flag === "1";
          return this._reply(seq, "USER", []);
        }
        if (sub === "DEL") {
          const id = args[1];
          const u = st.users.get(id);
          if (!u) return this._error(seq, "USER", 13);
          const bound = st.cards.some(c => c.user === id) || st.fps.some(f => f.user === id) || st.userPinUser === id;
          // 停用且有绑定时禁止删除，先撤销凭据或重新启用（docs/04 §3.1）。
          if (!u.enabled && bound) return this._error(seq, "USER", 10);
          st.users.delete(id);
          // 原子解绑：卡、指纹与单一用户密码保留凭据本体、清空绑定（协议 §3）
          for (const c of st.cards) if (c.user === id) c.user = null;
          for (const f of st.fps) if (f.user === id) f.user = null;
          if (st.userPinUser === id) st.userPinUser = null;
          return this._reply(seq, "USER", []);
        }
        // USER <id> → 用户名
        const u = st.users.get(sub);
        if (!u) return this._error(seq, "USER", 13);
        return this._reply(seq, "USER", [u.name]);
      }

      case "MODE": {
        if (args[0] !== "PEEK") return this._error(seq, "MODE", 7);
        if (args.length === 1) return this._reply(seq, "MODE", [st.peek ? "1" : "0"]);
        if (!["0", "1"].includes(args[1])) return this._error(seq, "MODE", 7);
        st.peek = args[1] === "1";
        return this._reply(seq, "MODE", []);
      }

      case "TEMPPW": {
        for (const [ref, t] of st.temps) {
          if (t.expire * 1000 <= Date.now() || (t.maxUses && !t.left)) st.temps.delete(ref);
        }
        const sub = args[0];
        if (sub === "ADD") {
          const [, pinVal, expire, maxUses] = args;
          if (!lockPinValid(pinVal ?? "")) return this._error(seq, "TEMPPW", 7);
          if (!st.synced) return this._error(seq, "TEMPPW", 7);
          if (Number(expire) * 1000 <= Date.now()) return this._error(seq, "TEMPPW", 7);
          if (st.temps.size >= MAX_TEMPS) return this._error(seq, "TEMPPW", 12);
          const activeTemps = [...st.temps.values()].filter(t =>
            t.expire * 1000 > Date.now() && (!t.maxUses || t.left));
          const duplicate = activeTemps.some(t => t.pin === pinVal);
          // 含完整普通码（含同值）一律冲突，即使防窥关闭；重复有效临时码同样 10
          const containsNormal = Boolean(st.userPin) && pinVal.includes(st.userPin);
          if (duplicate || containsNormal) return this._error(seq, "TEMPPW", 10);
          let ref;
          do { ref = "t" + randomBytes(8).toString("hex"); } while (st.temps.has(ref));
          st.temps.set(ref, {
            pin: pinVal,
            expire: Number(expire),
            maxUses: Number(maxUses),
            left: Number(maxUses),
            created: Date.now(),
          });
          return this._reply(seq, "TEMPPW", []);
        }
        if (sub === "LIST") return this._reply(seq, "TEMPPW", [String(st.temps.size)]);
        if (sub === "CLR") {
          st.temps.clear();
          return this._reply(seq, "TEMPPW", []);
        }
        if (sub === "DEL") {
          if (!st.temps.delete(args[1])) return this._error(seq, "TEMPPW", 4);
          return this._reply(seq, "TEMPPW", []);
        }
        // TEMPPW <index> → ref,expire,maxUses,left
        const list = [...st.temps.entries()].sort((a, b) => a[1].created - b[1].created);
        const item = list[Number(sub)];
        if (!item) return this._error(seq, "TEMPPW", 4);
        const [ref, t] = item;
        return this._reply(seq, "TEMPPW", [ref, String(t.expire), String(t.maxUses), String(t.maxUses === 0 ? 0 : t.left)]);
      }

      default:
        return this._error(seq, cmd, 7);
    }
  }

  /**
   * 启动后 30 秒内随机产生几条本地刷卡/失败事件，
   * 让页面一打开就有内容；之后停止，避免演示时记录乱跳。
   */
  _startScripted() {
    const begin = Date.now();
    const tick = () => {
      if (Date.now() - begin > 30_000) {
        clearInterval(this.scriptTimer);
        return;
      }
      const st = this.st;
      if (st.state !== 0 || !st.cards.length) return;
      if (Math.random() < 0.6) {
        const c = st.cards[Math.floor(Math.random() * st.cards.length)];
        this._setState(4);
        this._later(() => this._event("UNLOCK", ["R", c.uid, c.user ?? "--"]), 100);
      } else {
        this._setState(5);
        this._later(() => this._event("DENY", ["P", "--"]), 100);
      }
    };
    this.scriptTimer = setInterval(tick, 6000);
    this._later(tick, 1500);
  }
}
