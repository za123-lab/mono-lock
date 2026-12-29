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
  /**
   * @param {any} cfg
   * @param {{save?:(name:string)=>Promise<boolean>, getCursor?:(id:string)=>number|null, commitCursor?:(id:string,ev:number)=>Promise<boolean>}|null} [store]
   *   可选持久层接口：用于提交持久游标与业务落盘；缺省时游标仅存内存（单测用）。
   */
  constructor(cfg, store = null) {
    super();
    this.cfg = cfg;
    this.store = store;
    this.seq = 1;
    this.connGen = 0;
    this.splitter = new LineSplitter();
    this.online = this.handshaken = false;
    this.lastSeen = this.adminSessionAt = 0;
    this.pending = [];
    this.stat = {state:0,cards:null,fps:null,at:0};
    /** 已提交的设备事件游标（持久优先，见 index.js）；事件号严格递增。 */
    this.cursor = cfg.cursor ?? 0;
    this._writes = Promise.resolve();
    this._savedCursor = this.cursor;
    // ── SYNC 回放上下文（docs/42 §3.B.1，每次 SYNC 独立）──
    this.syncRemaining = null;   // 本轮还需接收的快照帧数（null=非回放）
    this.syncLastSeq = 0;        // 本轮已接收的最大回放号（判严格递增/批内重复）
    this._syncFrom = 0;          // 本轮 SYNC 的请求起点 afterId
    this._cursorBeforeReplay = 0;// 本轮开始前游标（判是否前进→疑似倒退）
    this._replayHappened = false;// 本轮是否真正收到过快照帧
    this._recovering = false;    // 本轮是否人工触发的从 0 恢复
    this._recoveryBase = 0;      // 人工恢复前的原游标
    this.recovery = null;        // 空窗口恢复态 {base,at}：等待同源新事件
    this.syncDone = false;
    this.calibrated = false;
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
    this.syncLastSeq = 0;
    this._syncFrom = 0;
    this._cursorBeforeReplay = 0;
    this._replayHappened = false;
    this._recovering = Boolean(this.recovery); // 空窗口恢复态跨重连延续，其余情况重置
    this._recoveryBase = this.recovery?.base ?? 0;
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

  get synced() { return this.syncDone && this.calibrated === true && !this.syncError; }
  get ready() { return this.handshaken && this.syncDone && this.calibrated === true; }

  /** 兼容既有字段名：lastEvent 即已提交游标（sim-sync 等既有消费者仍读取它）。 */
  get lastEvent() { return this.cursor; }
  set lastEvent(v) { this.cursor = v; }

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
      synced: this.synced,
      syncError: this.syncError,
      // 缺口诊断（docs/42 §3.C）：失败起点与时间；未知显示 null。recovering=空窗口等待新事件。
      conflict: (this.lastConflictAfter != null || this.lastConflictAt != null)
        ? { afterId: this.lastConflictAfter ?? null, at: this.lastConflictAt ?? null }
        : null,
      recovering: Boolean(this.recovery),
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
        // Wait for the prior connection's writes. Never skip an uncommitted
        // replay tail when a link drops between frames.
        const generation = this.connGen;
        this._writes.then(() => {
          if (generation !== this.connGen || !this.handshaken) return;
          this.cursor = this._savedCursor;
          this._requestSync();
        });
      } else if (kind === "event") {
        this.lastSeen = Date.now();
        if (this.syncRemaining !== null) {
          // ── 回放阶段（docs/42 §3.B.2）：以本轮请求起点为界判严格递增，
          //    已提交的历史帧也计入回放进度（去重交给 store/protocol），但不再重复计业务。
          if (seq <= this.syncLastSeq) {
            log.warn("NET", `回放帧乱序/重复 ${seq}（上一回放号 ${this.syncLastSeq}），中止本轮`);
            this._abortSync("REPLAY_ORDER");
            return;
          }
          this.syncLastSeq = seq;
          this._replayHappened = true;
          if (seq > this.cursor) this.cursor = seq;
          this.emit("event", frame);
          this.syncRemaining -= 1;
          if (this.syncRemaining <= 0) this._commitAndReady();
          continue;
        }
        // ── 普通增量：只接受大于已提交游标的事件；重复/乱序静默忽略，不越过游标。
        if (seq <= this.cursor) {
          if (seq < this.cursor) log.warn("NET", `忽略乱序事件 ${seq}（当前游标 ${this.cursor}）`);
          continue;
        }
        this.cursor = seq;
        this.emit("event", frame);
        if (this.recovery && seq > this.recovery.base) {
          // 空窗口恢复态收到同源新事件：落盘后恢复普通增量并校准。
          this._recovering = false;
          this._commitAndReady();
          continue;
        }
        const generation = this.connGen;
        this._saveThrough(seq).then(error => {
          if (!error || generation !== this.connGen || !this.handshaken) return;
          this._abortSync(error);
        });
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
        // 同一 TCP 块可能紧接回放事件，必须在 Promise 回调前同步装好本轮回放上下文。
        if (cmd === "SYNC" && !code) {
          const n = frame.payload.count;
          this.syncRemaining = Number.isSafeInteger(n) && n > 0 ? n : null;
          this.syncLastSeq = this._syncFrom ?? 0;
        }
        p.resolve(code ? {ok:false,code,msg:ERR_NAMES[code],seq} : {ok:true,payload:frame.payload,args:frame.args,seq});
      }
    }
  }

  /** HELLO 后请求补传。after 缺省为当前游标；人工恢复由 resyncFromZero()/空窗口恢复态传 0。 */
  _requestSync(after = this.cursor) {
    // 空窗口恢复态：重连继续从 0 拉取并保留原游标，避免反复以旧游标触发 CONFLICT。
    if (this.recovery) {
      this._recovering = true;
      this._recoveryBase = this.recovery.base;
      after = 0;
    }
    this.syncDone = false;
    this.syncRemaining = null;
    this.syncError = null;
    this.syncLastSeq = after;
    this._syncFrom = after;
    this._cursorBeforeReplay = this.cursor;
    this._replayHappened = false;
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
      if (count === 0) return this._onEmptySync(after);
      log.info("NET", `SYNC 待补事件 ${count} 条（afterId=${after}）`);
      this.syncTimer = setTimeout(() => {
        if (!this.handshaken || this.syncRemaining === null) return;
        log.error("NET", `SYNC 回放超时：仍缺 ${this.syncRemaining} 条，断开重连`);
        this.socket?.destroy();
      }, this.cfg.syncTimeoutMs ?? 15_000);
    }).catch(() => {});
  }

  /**
   * CONFLICT 人工核对后，从 0 重新拉取设备保留窗口（docs/04 §6.6、docs/42 §3）。
   * 受控入口：仅由受权网关内部/管理操作调用，浏览器不得直接发 SYNC（ws.js 已禁用）。
   * 保留 store 已落盘历史（不清空 records/alerts）；回放事件由 store 按 deviceId+eventId 去重。
   * 回放完成后重新 STAT 校准并恢复 ready；空窗口则进入待取得新事件态。
   * @returns {boolean} 是否已发起重新同步
   */
  resyncFromZero() {
    if (!this.online || !this.handshaken || !this.socket || this.socket.destroyed) return false;
    log.warn("NET", "人工核对后从 0 重新 SYNC（CONFLICT 恢复）");
    this._recovering = true;
    this._recoveryBase = this.cursor;
    this.syncError = null;
    this._requestSync(0);
    return true;
  }

  /** SYNC 应答 count=0：首次接入正常就绪；人工恢复且存在原游标时进入空窗口待新事件态。 */
  _onEmptySync(after) {
    if (this._recovering && this._recoveryBase > 0) {
      this.recovery = { base: this._recoveryBase, at: Date.now() };
      this.syncDone = false;
      this.calibrated = false;
      this.syncError = "CONFLICT";
      this.lastConflictAfter = this._recoveryBase;
      this.lastConflictAt = this.recovery.at;
      log.warn("NET", `空窗口恢复：从 0 无回放（afterId=${after}），保留游标 ${this._recoveryBase}，等待同源新事件`);
      this.emit("state", this.state());
      return;
    }
    return this._commitAndReady();
  }

  /** 回放异常（乱序/重复）中止本轮：断线重连，不推进游标、不宣告就绪。 */
  _abortSync(reason) {
    clearTimeout(this.syncTimer);
    this.syncTimer = null;
    this.syncRemaining = null;
    this.syncDone = false;
    this.calibrated = false;
    this.syncError = reason;
    log.warn("NET", `SYNC 回放中止（${reason}），断开重连`);
    this.emit("state", this.state());
    this.socket?.destroy();
  }

  /** 业务记录落盘（records/attendance/alerts）；缺省 store 视为成功。 */
  async _flushBusiness() {
    if (!this.store?.save) return true;
    try {
      const r = await Promise.all([
        this.store.save("records"), this.store.save("attendance"), this.store.save("alerts"),
      ]);
      return r.every(Boolean);
    } catch (err) {
      log.error("NET", `业务落盘失败：${err.message}`);
      return false;
    }
  }

  /** 提交持久游标；缺省 store 视为成功。 */
  // Capture the target before awaiting I/O. A later frame may already
  // have advanced this.cursor while the records file is being written.
  _saveThrough(target) {
    const task = this._writes.then(async () => {
      if (!(await this._flushBusiness())) return "STORE";
      if (target < this._savedCursor) return null;
      if (this.store?.commitCursor && !(await this.store.commitCursor(this.cfg.deviceId, target))) {
        return "STORE_CURSOR";
      }
      this._savedCursor = target;
      return null;
    }).catch(() => "STORE_CURSOR");
    this._writes = task;
    return task;
  }

  /**
   * 回放/恢复完成：先判是否真的前进，再业务落盘、提交游标，最后 STAT 校准。
   * 任一步失败都不宣告就绪（docs/42 §3.B.4、§5 S5）。
   */
  async _commitAndReady() {
    if (this.syncDone) return;
    this.syncDone = true; // 防重入：同一 TCP 块的后续帧不再触发第二次 submit
    clearTimeout(this.syncTimer);
    this.syncTimer = null;
    this.syncRemaining = null;
    // 疑似序号倒退/异源：本轮回放未带来更高事件号，禁止用同源重拉掩盖倒退（docs/42 §3.B.6）。
    if (this._replayHappened && this._cursorBeforeReplay > 0 && this.cursor <= this._cursorBeforeReplay) {
      this.syncDone = false;
      this.syncError = "CONFLICT";
      this.lastConflictAfter = this.cursor;
      this.lastConflictAt = Date.now();
      log.error("NET", `回放未带来更高事件号（游标 ${this.cursor} <= ${this._cursorBeforeReplay}），疑似序号复用/异源，转人工核对`);
      this.emit("state", this.state());
      return;
    }
    this.syncError = null;
    this.lastConflictAfter = null;
    this.lastConflictAt = null;
    const generation = this.connGen;
    const error = await this._saveThrough(this.cursor);
    if (generation !== this.connGen || !this.handshaken) return;
    if (error) {
      this.syncDone = false;
      this.syncError = error;
      log.error("NET", "事件或同步游标保存失败，保持未就绪");
      this.emit("state", this.state());
      return;
    }
    this.recovery = null;
    this._recovering = false;
    log.info("NET", "SYNC 回放完成，发送 STAT 校准");
    const res = await this.send("STAT", [], { silent: true }).catch(() => null);
    if (generation !== this.connGen || !this.handshaken) return;
    if (res?.ok) {
      this.calibrated = true;
      this.emit("stat", res.args);
      this.emit("state", this.state());
    } else {
      this.syncDone = false;
      this.socket?.destroy();
    }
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
