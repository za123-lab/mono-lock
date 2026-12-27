import net from "node:net";
import tls from "node:tls";
import { readFileSync } from "node:fs";
import { EventEmitter } from "node:events";
import { LineSplitter, decode, encode, ERR_NAMES, replyMatchesRequest } from "./frame.js";
import { LOCK_PIN_DEFAULT_LEN, lockPinValid } from "../../web/contract.mjs";
import { log } from "./log.js";

/** 握手/校准阶段也允许的指令；其余管理指令必须等 STAT 校准完成（ready）。 */
const READY_FREE_CMDS = new Set(["HELLO", "SYNC", "STAT", "TIME", "PING"]);

/**
 * 长码能力后缀（docs/04 §2、docs/42 §4）：
 * 仅通过认证 HELLO 的 firmware 标识末尾是否带该后缀判定设备支持 6～12 位 PIN；
 * 不凭协议版本 v6、浏览器自报或旧连接残留能力放开。断开/换机时 info 清空即清除能力。
 */
export const LONG_PIN_FW_SUFFIX = "-p12";

export class DeviceLink extends EventEmitter {
  constructor(cfg) {
    super();
    this.cfg = cfg;
    this.seq = 1;
    this.connGen = 0;
    this.splitter = new LineSplitter();
    this.online = this.handshaken = false;
    this.lastSeen = this.adminSessionAt = 0;
    this.pending = [];
    this.stat = {state:0,cards:null,fps:null,at:0};
    this.lastEvent = cfg.cursor ?? 0;
    this.syncRemaining = null;
    this.syncDone = false;
    this.syncTimer = null;
    this.syncError = null;
    // CONFLICT 缺口审计信息（供维护恢复入口记录；不参与鉴权）。
    this.lastConflictAfter = null;
    this.lastConflictAt = null;
  }

  async start() {
    const c = this.cfg;
    if (c.mock) {
      this.server = net.createServer(s => this._onConnection(s));
    } else {
      if (!c.ca || !c.cert || !c.key || !c.deviceId || !c.fingerprint)
        throw new Error("真机模式要求 LOCK_CA / LOCK_CERT / LOCK_KEY / LOCK_ID / LOCK_SHA256，详见 server/README.md");
      this.server = tls.createServer({
        ca:readFileSync(c.ca), cert:readFileSync(c.cert), key:readFileSync(c.key),
        requestCert:true, rejectUnauthorized:true, minVersion:"TLSv1.3", handshakeTimeout:8000
      }, s => {
        const peer = `${s.remoteAddress ?? "?"}:${s.remotePort ?? "?"}`;
        if (!s.authorized) {
          log.warn("NET", `TLS 客户端证书未通过校验，拒绝 ${peer} reason=${s.authorizationError ?? "?"}`);
          return s.destroy();
        }
        if (s.getPeerCertificate().fingerprint256 !== c.fingerprint) {
          log.warn("NET", `设备证书指纹不匹配，拒绝 ${peer}`);
          return s.destroy();
        }
        log.info("NET", `TLS1.3 双向认证通过 ${peer}`);
        this._onConnection(s);
      });
      this.server.on("tlsClientError", (err, sock) => {
        const peer = sock ? `${sock.remoteAddress ?? "?"}:${sock.remotePort ?? "?"}` : "?";
        log.warn("NET", `TLS 握手错误 ${peer} ${err?.code ?? err?.name ?? "ERR"}: ${err?.message ?? ""}`);
      });
    }
    return new Promise((resolve,reject) => {
      this.server.once("error",reject);
      this.server.listen(c.tcpPort, c.mock ? "127.0.0.1" : c.host, () => resolve(this));
    });
  }

  stop() {
    clearInterval(this.pingTimer);
    clearInterval(this.watchdog);
    clearInterval(this.timeSyncTimer);
    clearTimeout(this.syncTimer);
    for (const p of this.pending) {
      clearTimeout(p.timer);
      p.resolve({ ok: false, code: 6, msg: "服务端关闭", seq: p.seq });
    }
    this.pending = [];
    this.socket?.destroy();
    this.server?.close();
  }

  /**
   * 接入一个 socket。mock 模式仅接本机回环连接。
   * @param {net.Socket} socket
   */
  _onConnection(socket) {
    const peer = `${socket.remoteAddress ?? "?"}:${socket.remotePort ?? "?"}`;

    if (this.socket) {
      log.warn("NET", `拒绝新连接 ${peer}：已有设备连接占用`);
      return socket.destroy();
    }
    const helloDeadline = setTimeout(() => {
      log.warn("NET", `HELLO 超时 ${peer}，断开`);
      socket.destroy();
    }, 8000);
    socket.once("close", () => clearTimeout(helloDeadline));
    this.helloDeadline = helloDeadline;
    this.socket = socket;
    this.connGen += 1;
    this.splitter.reset();
    this.online = true;
    this.handshaken = false;
    this.info = null;
    this.stat = {state:0,cards:null,fps:null,at:0};
    this.lastSeen = Date.now();
    this.adminSessionAt = 0;
    this.syncRemaining = null;
    this.syncDone = false;
    this.calibrated = false;
    this.syncError = null;
    clearTimeout(this.syncTimer);
    this.syncTimer = null;
    log.info("NET", `设备已接入 ${peer}，等待 HELLO`);

    socket.setNoDelay(true);
    socket.on("data", (chunk) => this._onData(chunk));
    socket.on("error", (err) => log.warn("NET", `socket 错误：${err.message}`));
    socket.on("end", () => log.warn("NET", "对端 FIN（end）"));
    socket.on("timeout", () => log.warn("NET", "socket 超时"));
    socket.on("close", (hadErr) => {
      log.warn("NET", `socket close hadError=${hadErr} 是否当前 socket=${this.socket === socket}`);
      if (this.socket !== socket) return;
      log.warn("NET", "设备断开");
      this.socket = null;
      this.info = null; /* 断开即清除固件能力，重连必须重新 HELLO 确认 */
      this.online = false;
      this.handshaken = false;
      this.adminSessionAt = 0;
      this.syncRemaining = null;
      this.syncDone = false;
      clearTimeout(this.syncTimer);
      this.syncTimer = null;
      this._rejectAll(6, "链路断开");
      this.emit("state", this.state());
    });

    this._startTimers();
    this.emit("state", this.state());
  }

  _startTimers() {
    clearInterval(this.pingTimer);
    clearInterval(this.watchdog);
    clearInterval(this.timeSyncTimer);

    // 心跳：每 10 s 发 PING；顺带判断设备是否失联。
    this.pingTimer = setInterval(() => {
      if (!this.online) return;
      this.send("PING", []).catch(() => {});
    }, this.cfg.pingMs);

    this.watchdog = setInterval(() => {
      if (!this.online) return;
      if (Date.now() - this.lastSeen > this.cfg.deviceSilenceMs) {
        log.warn("NET", `${Math.round(this.cfg.deviceSilenceMs / 1000)} s 无任何应答，判定链路失效`);
        this.socket?.destroy();
      }
    }, Math.max(1000, Math.floor(this.cfg.pingMs / 2)));

    // 对时：每小时 TIME（协议 §6）。HELLO 应答已带一次时间。
    this.timeSyncTimer = setInterval(() => {
      if (!this.handshaken) return;
      this.send("TIME", [String(Math.floor(Date.now() / 1000))], { silent: true }).catch(() => {});
    }, this.cfg.timeSyncMs);
  }

  get ready() { return this.handshaken && this.syncDone && this.calibrated === true; }

  /** 当前连接是否声明支持 6～12 位 PIN（仅认证 HELLO 的固件标识后缀；断开/换机清除）。 */
  get supportsLongPin() {
    return Boolean(this.online && this.handshaken &&
      typeof this.info?.fw === "string" && this.info.fw.endsWith(LONG_PIN_FW_SUFFIX));
  }

  state() {
    return {
      online: this.online,
      ready: this.ready,
      fw: this.info?.fw ?? null,
      proto: this.info?.proto ?? null,
      pinLong: this.supportsLongPin,
      lastSeen: this.lastSeen,
      state: this.stat.state,
      cards: this.stat.cards,
      fps: this.stat.fps,
      admin: Date.now() - this.adminSessionAt < this.cfg.sessionMs,
      adminAt: this.adminSessionAt,
      synced: this.syncDone,
      syncError: this.syncError,
    };
  }

  _onData(chunk) {
    const {lines,dropped} = this.splitter.push(chunk);
    if (dropped) log.warn("NET", "丢弃损坏记录");
    for (const line of lines) {
      const frame = decode(line);
      if (!frame) { log.warn("NET", "非法 v6 记录"); continue; }
      const {seq,cmd,args,kind,code} = frame;
      if (!this.handshaken) {
        if (kind !== "request" || cmd !== "HELLO" || args[0] !== this.cfg.deviceId)
          return this.socket.destroy();
        clearTimeout(this.helloDeadline);
        this.lastSeen = Date.now();
        this.info = {fw:args[1],proto:"6.0",helloAt:this.lastSeen};
        this.handshaken = true;
        log.info("NET", `HELLO 通过 fw=${args[1]} peer=${this.socket.remoteAddress ?? "?"}:${this.socket.remotePort ?? "?"}`);
        this.socket.write(encode(seq,"reply","HELLO",[String(Math.floor(Date.now()/1000))]));
        this.emit("hello",this.info);
        this.emit("state",this.state());
        this._requestSync();
      } else if (kind === "event") {
        if (seq <= this.lastEvent) {
          // 游标只增不减；重复回放静默忽略，乱序小号告警但不越过游标
          if (seq < this.lastEvent) log.warn("NET", `忽略乱序事件 ${seq}（当前游标 ${this.lastEvent}）`);
          continue;
        }
        this.lastSeen = Date.now();
        this.lastEvent = seq;
        this.emit("event",frame);
        if (this.syncRemaining !== null) {
          this.syncRemaining -= 1;
          if (this.syncRemaining <= 0) this._finishSync();
        }
      } else if (kind === "reply" || kind === "error") {
        const i = this.pending.findIndex(p => p.seq === seq && p.cmd === cmd);
        if (i < 0) continue;
        const p = this.pending[i];
        // 应答形状必须与请求匹配；不匹配的迟到/错操作应答不改变状态，也不续活
        if (kind === "reply" && !replyMatchesRequest(cmd, p.args, frame.args)) {
          log.warn("NET", `${cmd} 应答形状与请求不匹配，已忽略`);
          continue;
        }
        this.pending.splice(i,1);
        clearTimeout(p.timer);
        this.lastSeen = Date.now();
        if (code === 8) this.adminSessionAt = 0;
        if (cmd === "AUTH") this.adminSessionAt = code ? 0 : this.lastSeen;
        if (cmd === "SYNC" && code) log.warn("NET", "事件补传失败，请核查游标");
        // 同一 TCP 块可能紧接回放事件，必须在 Promise 回调前设置剩余数。
        if (cmd === "SYNC" && !code) this.syncRemaining = frame.payload.count;
        p.resolve(code ? {ok:false,code,msg:ERR_NAMES[code],seq} : {ok:true,payload:frame.payload,args:frame.args,seq});
      }
    }
  }

  /** HELLO 后请求补传；收到 count 后等待回放完成，再发 STAT 校准状态。
   *  after 缺省为当前游标 lastEvent；CONFLICT 人工核对后由 resyncFromZero() 传 0。 */
  _requestSync(after = this.lastEvent) {
    this.syncDone = false;
    this.syncRemaining = null;
    this.syncError = null;
    clearTimeout(this.syncTimer);
    this.syncTimer = null;
    this.send("SYNC", [String(after)]).then((res) => {
      if (!this.handshaken || !res) return;
      if (!res.ok) {
        if (res.code === 10) {
          this.syncError = "CONFLICT";
          this.lastConflictAfter = Number(after);
          this.lastConflictAt = Date.now();
          log.error("NET", `SYNC 游标缺口（afterId=${after}），需人工核对后从 0 重新拉取`);
          // 缺口必须推给网页：保持连接但不就绪，页面显示 syncError 并禁止管理操作。
          this.emit("state", this.state());
        } else {
          this.socket?.destroy();
          this.syncError = res.msg ?? "SYNC_FAIL";
          log.warn("NET", `SYNC 失败 code=${res.code}`);
        }
        return;
      }
      const count = res.payload.count;
      if (!Number.isSafeInteger(count) || count < 0) {
        this.syncError = "PARAM";
        log.warn("NET", "SYNC 应答无法解析");
        this.emit("state", this.state());
        return;
      }
      if (this.syncDone) return;
      log.info("NET", `SYNC 待补事件 ${count} 条（afterId=${after}）`);
      if (count === 0) return this._finishSync();
      this.syncTimer = setTimeout(() => {
        if (!this.handshaken || this.syncRemaining === null) return;
        log.error("NET", `SYNC 回放超时：仍缺 ${this.syncRemaining} 条，断开重连`);
        this.socket?.destroy();
      }, this.cfg.syncTimeoutMs ?? 15_000);
    }).catch(() => {});
  }

  /**
   * CONFLICT 人工核对后，从 0 重新拉取设备保留窗口（docs/04 §6.6）。
   * 受控入口：仅由受权网关内部/管理操作调用，浏览器不得直接发 SYNC（ws.js 已禁用）。
   * 保留 store 已落盘历史（不清空 records/alerts）；回放事件由 store 按 deviceId+eventId 去重。
   * 回放完成后 _finishSync() 会重新 STAT 校准并恢复 ready。
   * @returns {boolean} 是否已发起重新同步
   */
  resyncFromZero() {
    if (!this.online || !this.handshaken || !this.socket || this.socket.destroyed) return false;
    log.warn("NET", "人工核对后从 0 重新 SYNC（CONFLICT 恢复）");
    this.syncError = null;
    this._requestSync(0);
    return true;
  }

  _finishSync() {
    clearTimeout(this.syncTimer);
    this.syncTimer = null;
    this.syncRemaining = null;
    this.syncDone = true;
    log.info("NET", "SYNC 回放完成，发送 STAT 校准");
    this.send("STAT", [], { silent: true }).then((res) => {
      if (res?.ok) {
        this.calibrated = true;
        this.emit("stat", res.args);
      } else this.socket?.destroy();
    }).catch(() => {});
  }

  _rejectAll(code, msg) {
    for (const p of this.pending.splice(0)) {
      clearTimeout(p.timer);
      p.resolve({ ok:false,code,msg,seq:p.seq });
    }
  }

  async send(cmd,args = [],opts = {}) {
    if (!this.handshaken || !this.socket || this.socket.destroyed)
      return {ok:false,code:6,msg:"设备未就绪"};
    // 未完成 SYNC + STAT 校准前，任何管理/写入指令都不得下发（04 §6、07 §4.3）。
    if (!this.ready && !READY_FREE_CMDS.has(cmd))
      return {ok:false,code:6,msg:"设备未就绪"};
    if (cmd === "HELLO") return {ok:false,code:7,msg:"PARAM"};
    // 长码仅下发到已声明支持的设备；旧设备收到 7～12 位 PIN 一律按参数非法拒绝，不试写、不截断、不降级。
    let pinArg;
    if (cmd === "SETPW" && args.length >= 1) pinArg = args[0];
    else if (cmd === "TEMPPW" && args[0] === "ADD") pinArg = args[1];
    if (typeof pinArg === "string" && lockPinValid(pinArg) &&
        pinArg.length > LOCK_PIN_DEFAULT_LEN && !this.supportsLongPin)
      return {ok:false,code:7,msg:"PARAM"};
    if (this.pending.length >= 16) return {ok:false,code:1,msg:"BUSY"};
    const seq = this.seq++;
    let raw;
    try { raw = encode(seq,"request",cmd,args); }
    catch { return {ok:false,code:7,msg:"PARAM"}; }
    // 只自动重发无副作用查询。开锁超时意味着结果未知。
    let retries = ["PING","STAT","CARDS","CARD","FPCNT"].includes(cmd) ? this.cfg.cmdRetries : 0;
    return new Promise(resolve => {
      const p = {seq,cmd,args,resolve};
      const attempt = () => {
        this.socket.write(raw);
        p.timer = setTimeout(() => {
          if (retries-- > 0) return attempt();
          this.pending.splice(this.pending.indexOf(p),1);
          resolve({ok:false,code:9,msg:"TIMEOUT",seq});
        },opts.timeoutMs ?? this.cfg.cmdTimeoutMs);
      };
      this.pending.push(p);
      attempt();
    });
  }
}
