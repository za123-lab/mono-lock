import net from "node:net";
import tls from "node:tls";
import { readFileSync } from "node:fs";
import { EventEmitter } from "node:events";
import { LineSplitter, decode, encode, ERR_NAMES } from "./frame.js";
import { log } from "./log.js";

export class DeviceLink extends EventEmitter {
  constructor(cfg) {
    super();
    this.cfg = cfg;
    this.seq = 1;
    this.splitter = new LineSplitter();
    this.online = this.handshaken = false;
    this.lastSeen = this.adminSessionAt = 0;
    this.pending = [];
    this.stat = {state:0,cards:null,fps:null,at:0};
    this.lastEvent = cfg.cursor ?? 0;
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
        if (!s.authorized || s.getPeerCertificate().fingerprint256 !== c.fingerprint) return s.destroy();
        this._onConnection(s);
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

    if (this.socket) return socket.destroy();
    socket.setTimeout(8000, () => socket.destroy());
    this.socket = socket;
    this.splitter.reset();
    this.online = true;
    this.handshaken = false;
    this.info = null;
    this.stat = {state:0,cards:null,fps:null,at:0};
    this.lastSeen = Date.now();
    this.adminSessionAt = 0;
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
      this.online = false;
      this.handshaken = false;
      this.adminSessionAt = 0;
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

  state() {
    return {
      online: this.online,
      ready: this.handshaken,
      fw: this.info?.fw ?? null,
      proto: this.info?.proto ?? null,
      lastSeen: this.lastSeen,
      state: this.stat.state,
      cards: this.stat.cards,
      fps: this.stat.fps,
      admin: Date.now() - this.adminSessionAt < this.cfg.sessionMs,
      adminAt: this.adminSessionAt,
    };
  }

  _onData(chunk) {
    const {lines,dropped} = this.splitter.push(chunk);
    if (dropped) log.warn("NET", "丢弃损坏记录");
    for (const line of lines) {
      const frame = decode(line);
      if (!frame) { log.warn("NET", "非法 v5 记录"); continue; }
      const {seq,cmd,args,kind,code,data} = frame;
      if (!this.handshaken) {
        if (kind !== "request" || cmd !== "HELLO" || args[0] !== this.cfg.deviceId)
          return this.socket.destroy();
        this.socket.setTimeout(0);
        this.lastSeen = Date.now();
        this.info = {fw:args[1],proto:"5.0",helloAt:this.lastSeen};
        this.handshaken = true;
        this.socket.write(encode(seq,"reply","HELLO",[String(Math.floor(Date.now()/1000))]));
        this.emit("hello",this.info);
        this.emit("state",this.state());
        this.send("SYNC",[String(this.lastEvent)]);
      } else if (kind === "event") {
        if (seq <= this.lastEvent) continue;
        this.lastSeen = Date.now();
        this.lastEvent = seq;
        this.emit("event",frame);
      } else if (kind === "reply" || kind === "error") {
        const i = this.pending.findIndex(p => p.seq === seq && p.cmd === cmd);
        if (i < 0) continue;
        const [p] = this.pending.splice(i,1);
        clearTimeout(p.timer);
        this.lastSeen = Date.now();
        if (code === 8) this.adminSessionAt = 0;
        if (cmd === "AUTH") this.adminSessionAt = code ? 0 : this.lastSeen;
        if (cmd === "SYNC" && code) log.warn("NET", "事件补传失败，请核查游标");
        p.resolve(code ? {ok:false,code,msg:ERR_NAMES[code],seq} : {ok:true,data,seq});
      }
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
    if (cmd === "HELLO") return {ok:false,code:7,msg:"PARAM"};
    if (this.pending.length >= 16) return {ok:false,code:1,msg:"BUSY"};
    const seq = this.seq++;
    let raw;
    try { raw = encode(seq,"request",cmd,args); }
    catch { return {ok:false,code:7,msg:"PARAM"}; }
    // 只自动重发无副作用查询。开锁超时意味着结果未知。
    let retries = ["PING","STAT","CARDS","CARD","FPCNT"].includes(cmd) ? this.cfg.cmdRetries : 0;
    return new Promise(resolve => {
      const p = {seq,cmd,resolve};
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
