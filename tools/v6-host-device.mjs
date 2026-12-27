// 主机互通设备端适配层（v0.4.0/N1、N3）。
//
// 边界：
//   - 设备业务裁决（管理口令、守卫、改密/录卡/删卡/录指纹/删指纹/开锁）全部由
//     firmware/test/host/net_admin_fixture.c 中 #include 的真实 lock_integ.c 执行；
//   - 本文件只做 v6 传输编解码、请求去重、异步 WAIT/终态事件、事件窗口转发；
//   - 不是生产设备端网络实现，也不替代实板 ESP-01/TLS 链路。
import { spawn } from "node:child_process";
import { encode, decode, LineSplitter } from "../server/src/frame.js";
import { normalizeWindowEvent, encodeWindowEvent } from "../server/src/sim-sync.js";

const SESSION_MS = 300_000;
const CMD_TIMEOUT_EVENT = 30_000;

/** stdio 控制真实 C 管理 fixture。 */
export class NetAdminFixture {
  constructor(exe, env = {}) {
    this.exe = exe;
    this.proc = spawn(exe, [], {
      stdio: ["pipe", "pipe", "pipe"],
      windowsHide: true,
      env: { ...process.env, ...env },
    });
    this.buf = "";
    this.lines = [];
    this.waiters = [];
    this.stderr = "";
    this.exit = null;
    this.chain = Promise.resolve();
    this.proc.stdout.setEncoding("utf8");
    this.proc.stderr.setEncoding("utf8");
    this.proc.stdout.on("data", (c) => this._onData(c));
    this.proc.stderr.on("data", (c) => { this.stderr += c; });
    // 子进程可能先于 stop() 的 QUIT 写入而退出：吞掉 stdin 的 EPIPE/ECONNRESET，
    // 避免测试清理阶段抛未捕获异常（docs/42 §8.5）。
    this.proc.stdin.on("error", () => {});
    this.proc.on("exit", (code, signal) => {
      this.exit = { code, signal };
      for (const w of this.waiters.splice(0)) w.reject(new Error(`fixture exited ${code}/${signal}: ${this.stderr.slice(-300)}`));
    });
  }

  _onData(chunk) {
    this.buf += chunk;
    for (;;) {
      const i = this.buf.indexOf("\n");
      if (i < 0) break;
      let line = this.buf.slice(0, i);
      this.buf = this.buf.slice(i + 1);
      if (line.endsWith("\r")) line = line.slice(0, -1);
      if (!line) continue;
      if (this.waiters.length) this.waiters.shift().resolve(line);
      else this.lines.push(line);
    }
  }

  _read(timeoutMs = 5000) {
    if (this.lines.length) return Promise.resolve(this.lines.shift());
    return new Promise((resolve, reject) => {
      const w = {
        resolve: (l) => { clearTimeout(t); resolve(l); },
        reject: (e) => { clearTimeout(t); reject(e); },
      };
      const t = setTimeout(() => {
        const idx = this.waiters.indexOf(w);
        if (idx >= 0) this.waiters.splice(idx, 1);
        reject(new Error(`fixture timeout; stderr=${this.stderr.slice(-300)}`));
      }, timeoutMs);
      this.waiters.push(w);
    });
  }

  _run(fn) {
    const p = this.chain.then(fn, fn);
    this.chain = p.then(() => {}, () => {});
    return p;
  }

  _ctl(text) {
    return this._run(async () => {
      if (this.exit) throw new Error(`fixture not running: ${this.stderr.slice(-300)}`);
      this.proc.stdin.write(`${text}\n`);
      const line = await this._read();
      if (!line.startsWith("#C ")) throw new Error(`unexpected control line: ${line}`);
      return JSON.parse(line.slice(3));
    });
  }

  async events(afterId) {
    return this._run(async () => {
      this.proc.stdin.write(`EVENTS ${afterId}\n`);
      const line = await this._read();
      if (!line.startsWith("#C ")) throw new Error(`unexpected control line: ${line}`);
      const ctl = JSON.parse(line.slice(3));
      const events = [];
      for (let i = 0; i < (ctl.count ?? 0); i++) {
        const raw = await this._read();
        events.push(normalizeWindowEvent(JSON.parse(raw)));
      }
      return { ...ctl, events };
    });
  }

  ping() { return this._ctl("PING"); }
  auth(password) { return this._ctl(`AUTH ${password}`); }
  sessionClear() { return this._ctl("SESSION_CLEAR"); }
  pinSet(session, pin, user) { return this._ctl(`PIN_SET ${session} ${pin} ${user ?? 0}`); }
  userAdd(id, name) { return this._ctl(`USER_ADD ${id} ${name}`); }
  cardEnroll(session, user, timeoutMs) { return this._ctl(`CARD_ENROLL ${session} ${user ?? 0} ${timeoutMs}`); }
  cardRevoke(session, uid) { return this._ctl(`CARD_REVOKE ${session} ${uid}`); }
  fpEnroll(session, user, timeoutMs) { return this._ctl(`FP_ENROLL ${session} ${user ?? 0} ${timeoutMs}`); }
  fpDelete(session, page, timeoutMs) { return this._ctl(`FP_DELETE ${session} ${page} ${timeoutMs}`); }
  unlock(session) { return this._ctl(`UNLOCK ${session}`); }
  stat() { return this._ctl("STAT"); }
  adminStatus() { return this._ctl("ADMIN_STATUS"); }
  pwinfo() { return this._ctl("PWINFO"); }
  cards() { return this._ctl("CARDS"); }
  cardlist(offset) { return this._ctl(`CARDLIST ${offset ?? 0}`); }
  fpcnt() { return this._ctl("FPCNT"); }
  fplist(afterPage) { return this._ctl(`FPLIST ${afterPage ?? 0}`); }
  reserveEvent() { return this._ctl("RESERVE_EVENT"); }
  advance(ms) { return this._ctl(`ADVANCE ${ms}`); }
  card(hex) { return this._ctl(`CARD ${hex}`); }
  cardRemove() { return this._ctl("CARDREMOVE"); }
  finger(kind) { return this._ctl(`FINGER ${kind}`); }
  fingerPage(page) { return this._ctl(`FINGERPAGE ${page}`); }
  type(digits) { return this._ctl(`TYPE ${digits}`); }
  store(on) { return this._ctl(`STORE ${on}`); }
  storeFail(on) { return this._ctl(`STOREFAIL ${on}`); }
  notifyFail(on) { return this._ctl(`NOTIFYFAIL ${on}`); }
  clock(sec, trusted = 1) { return this._ctl(`CLOCK ${sec} ${trusted}`); }
  modeGet(session) { return this._ctl(`MODE_GET ${session}`); }
  modeSet(session, flag) { return this._ctl(`MODE_SET ${session} ${flag ? 1 : 0}`); }
  tempAdd(session, pin, expireSec, maxUses) { return this._ctl(`TEMP_ADD ${session} ${pin} ${expireSec} ${maxUses}`); }
  tempList(session) { return this._ctl(`TEMP_LIST ${session}`); }
  tempGet(session, index) { return this._ctl(`TEMP_GET ${session} ${index}`); }
  tempDel(session, ref) { return this._ctl(`TEMP_DEL ${session} ${ref}`); }
  tempClr(session) { return this._ctl(`TEMP_CLR ${session}`); }
  fpDelay(ms) { return this._ctl(`FPDELAY ${ms}`); }
  reset() { return this._ctl("RESET"); }

  stop() {
    try { if (this.proc.stdin.writable) this.proc.stdin.write("QUIT\n"); } catch { /* ignore */ }
    try { this.proc.kill(); } catch { /* ignore */ }
  }
}

function mapSetpw(rc) {
  if (rc === -8) return 8;
  if (rc === -1) return 7;
  if (rc === -3) return 13;
  if (rc === -4) return 10;
  return 1;
}
function mapCardBegin(rc) {
  if (rc === -8) return 8;
  if (rc === -1) return 7;
  if (rc === -2) return 3;
  if (rc === -3) return 13;
  if (rc === -4) return 10;
  return 1;
}
function mapCardOp(rc) {
  if (rc === -8) return 8;
  if (rc === -1) return 7;
  if (rc === -3) return 4;
  if (rc === -4) return 10;
  return 1;
}
function mapFpBegin(rc) {
  if (rc === -8) return 8;
  if (rc === -1) return 7;
  if (rc === -2) return 5;
  if (rc === -3) return 13;
  if (rc === -4) return 10;
  return 1;
}
function mapFpDelete(rc) {
  if (rc === -8) return 8;
  if (rc === -1) return 7;
  if (rc === -3) return 5;
  if (rc === -4) return 10;
  return 1;
}
function cardFailCode(rc) {
  if (rc === -5 || rc === -9) return 14;
  if (rc === -21) return 9;
  if (rc === -4) return 10;
  if (rc === -2) return 3;
  if (rc === -3) return 13;
  return 2;
}
function fpFailCode(rc) {
  if (rc === -5 || rc === -9) return 14;
  if (rc === -21) return 9;
  if (rc === -4) return 10;
  return 5;
}
/* 与板端 net_board.c map_mode_rc / map_temp_rc 同语义（仅主机适配用）。 */
function mapModeRc(rc) {
  if (rc === -5 || rc === -9) return 14;
  if (rc === -21) return 9;
  if (rc === 0) return 0;
  if (rc === -8) return 8;
  if (rc === -1 || rc === -7) return 7;
  return 1;
}
function mapTempRc(rc) {
  if (rc === -5 || rc === -9) return 14;
  if (rc === -21) return 9;
  if (rc === 0) return 0;
  if (rc > 0) {
    if (rc === 1 || rc === 2 || rc === 3) return 7;
    if (rc === 4) return 12;
    if (rc === 5 || rc === 6) return 10;
    if (rc === 9) return 4;
    return 1;
  }
  if (rc === -8) return 8;
  if (rc === -1 || rc === -7) return 7;
  if (rc === -3) return 4;
  if (rc === -4) return 10;
  return 1;
}
function failCodeFor(cmd, rc) {
  if (rc === -5 || rc === -9) return 14;
  if (rc === -21) return 9;
  switch (cmd) {
    case "SETPW": return mapSetpw(rc);
    case "CARDADD": return mapCardBegin(rc);
    case "CARDDEL": return mapCardOp(rc);
    case "FPADD": return mapFpBegin(rc);
    case "FPDEL": return mapFpDelete(rc);
    default: return rc === -8 ? 8 : rc === -1 ? 7 : 1;
  }
}

/**
 * 单连接 v6 设备端处理器（主机互通）。
 * 连接断开后必须销毁；重连新建实例并重新 HELLO。
 */
export class HostV6Device {
  constructor({ socket, fixture, deviceId, firmware = "0.4.0-host", adminPassword, sessionMs = SESSION_MS, pollMs = 60, onLog }) {
    this.socket = socket;
    this.fixture = fixture;
    this.deviceId = deviceId;
    this.firmware = firmware;
    this.adminPassword = adminPassword;
    this.sessionMs = sessionMs;
    this.pollMs = pollMs;
    this.onLog = onLog ?? (() => {});
    this.splitter = new LineSplitter();
    this.reqSeq = 1;
    this.helloDone = false;
    this.synced = false; // 首次 SYNC 应答并回放完成前不得主动发送事件
    this.closed = false;
    this.cursor = 0;
    this.maxReqSeq = 0;
    this.replyCache = new Map();
    this.adminSession = 0;
    this.adminAt = 0;
    this.pending = null; // { op, seq, cmd, args, startedAt }
    this.holdReply = null; // { seq, cmd, args, startedAt }
    this.pollTimer = null;
    this.queue = Promise.resolve();

    socket.on("data", (c) => this._onData(c));
    socket.on("close", () => this._onClose());
    socket.on("error", () => this._onClose());
  }

  start() {
    this._write(encode(this.reqSeq++, "request", "HELLO", [this.deviceId, this.firmware]));
    this.pollTimer = setInterval(() => { this._enqueue(() => this._tick()); }, this.pollMs);
    if (typeof this.pollTimer.unref === "function") this.pollTimer.unref();
  }

  close() {
    this._onClose();
    try { this.socket.destroy(); } catch { /* ignore */ }
  }

  _onClose() {
    if (this.closed) return;
    this.closed = true;
    clearInterval(this.pollTimer);
    this.pollTimer = null;
    this.adminSession = 0;
    this.adminAt = 0;
    this.pending = null;
    this.holdReply = null;
    this.fixture.sessionClear().catch(() => {});
  }

  _write(text) {
    if (!this.closed && this.socket.writable) this.socket.write(text);
  }

  _enqueue(fn) {
    const p = this.queue.then(fn, fn);
    this.queue = p.then(() => {}, () => {});
    return p;
  }

  _onData(chunk) {
    const { lines } = this.splitter.push(chunk);
    for (const line of lines) {
      const frame = decode(line);
      if (!frame) { this.onLog("warn", "host-device: 丢弃非法 v6 记录"); continue; }
      if (frame.kind === "reply" && !this.helloDone) {
        if (frame.seq === 1 && frame.cmd === "HELLO") {
          this.helloDone = true;
          // HELLO 应答携带首次对时（docs/04 §6）：主机夹具同样只在可信时间下签发临时码。
          this.fixture.clock(Number(frame.args?.[0] ?? 0), 1).catch(() => {});
        }
        continue;
      }
      if (frame.kind !== "request") continue;
      this._enqueue(() => this._handleRequest(frame));
    }
  }

  _respond(seq, cmd, { ok, args = [], code }) {
    const wire = ok ? encode(seq, "reply", cmd, args) : encode(seq, "error", cmd, [String(code)]);
    this._write(wire);
    return { ok, args, ...(ok ? {} : { code }) };
  }

  async _handleRequest(frame) {
    if (this.closed) return;
    const { seq, cmd, args } = frame;
    if (seq <= this.maxReqSeq) {
      const hit = this.replyCache.get(seq);
      if (hit && hit.args === JSON.stringify(args)) {
        this._write(hit.wire);
      } else {
        this._write(encode(seq, "error", cmd, ["10"]));
      }
      return;
    }
    this.maxReqSeq = seq;

    const finish = (resp, cache = true) => {
      if (cache) this.replyCache.set(seq, { args: JSON.stringify(args), wire: encode(seq, resp.ok ? "reply" : "error", cmd, resp.ok ? resp.args : [String(resp.code)]) });
      this._write(encode(seq, resp.ok ? "reply" : "error", cmd, resp.ok ? resp.args : [String(resp.code)]));
      return resp;
    };

    if (cmd === "PING") return finish({ ok: true, args: [] });
    if (cmd === "TIME") {
      await this.fixture.clock(Number(args[0]), 1).catch(() => {});
      return finish({ ok: true, args: [] });
    }

    if (this.pending || this.holdReply) {
      if (cmd !== "PING" && cmd !== "STAT") return finish({ ok: false, code: 1 });
    }

    if (cmd === "SYNC") {
      const afterId = Number(args[0]);
      const snap = await this.fixture.events(afterId);
      if (snap.code !== 0) return finish({ ok: false, code: snap.code });
      // 应答条数必须等于本次实际发送条数：SYNC(0) 重放必须重发全部保留事件，
      // 不能因 cursor 已推进而少发（否则网关会一直等缺失的回放事件直至超时）。
      const events = snap.events;
      const resp = finish({ ok: true, args: [String(events.length)] });
      if (afterId > this.cursor) this.cursor = afterId;
      for (const ev of events) {
        this._write(encodeWindowEvent(ev));
        if (ev.id > this.cursor) this.cursor = ev.id;
      }
      this.synced = true;
      return resp;
    }

    if (cmd === "STAT") {
      const st = await this.fixture.stat();
      return finish({ ok: true, args: [String(st.state), String(st.cards), String(st.fps)] });
    }

    if (cmd === "AUTH") {
      const res = await this.fixture.auth(args[0] ?? "");
      if (!res.ok) return finish({ ok: false, code: res.code });
      this.adminSession = res.session;
      this.adminAt = Date.now();
      return finish({ ok: true, args: [] });
    }

    if (!this._adminValid()) return finish({ ok: false, code: 8 });

    switch (cmd) {
      case "PWINFO": {
        const r = await this.fixture.pwinfo();
        return finish({ ok: true, args: [r.user ? String(r.user) : "--"] });
      }
      case "CARDS": {
        const r = await this.fixture.cards();
        return finish({ ok: true, args: [String(r.count)] });
      }
      case "CARDLIST": {
        const off = Number(args[0] ?? 0);
        const r = await this.fixture.cardlist(off);
        const items = r.items.slice(0, 32).map((it) => `${it.uid},${it.user ? it.user : "--"}`);
        return finish({ ok: true, args: items });
      }
      case "FPCNT": {
        const r = await this.fixture.fpcnt();
        return finish({ ok: true, args: [String(r.count)] });
      }
      case "FPLIST": {
        const after = Number(args[0] ?? 0);
        const r = await this.fixture.fplist(after);
        const items = r.items.slice(0, 20).map((it) => `${it.page},${it.user ? it.user : "--"}`);
        return finish({ ok: true, args: items });
      }
      case "SETPW": {
        const r = await this.fixture.pinSet(this.adminSession, args[0], args[1] ? Number(args[1]) : 0);
        if (r.rc !== 0) return finish({ ok: false, code: failCodeFor("SETPW", r.rc) });
        this._touchAdmin();
        return finish({ ok: true, args: [] });
      }
      case "CARDADD": {
        const r = await this.fixture.cardEnroll(this.adminSession, args[0] ? Number(args[0]) : 0, CMD_TIMEOUT_EVENT);
        if (r.rc !== 0) return finish({ ok: false, code: failCodeFor("CARDADD", r.rc) });
        this._touchAdmin();
        this.pending = { op: "CARDADD", seq, cmd, args, startedAt: Date.now() };
        return finish({ ok: true, args: ["WAIT"] });
      }
      case "CARDDEL": {
        const r = await this.fixture.cardRevoke(this.adminSession, args[0]);
        if (r.rc !== 0) return finish({ ok: false, code: failCodeFor("CARDDEL", r.rc) });
        this._touchAdmin();
        return finish({ ok: true, args: [] });
      }
      case "FPADD": {
        const r = await this.fixture.fpEnroll(this.adminSession, 0, CMD_TIMEOUT_EVENT);
        if (r.rc !== 0) return finish({ ok: false, code: failCodeFor("FPADD", r.rc) });
        this._touchAdmin();
        this.pending = { op: "FPADD", seq, cmd, args, startedAt: Date.now() };
        return finish({ ok: true, args: ["WAIT"] });
      }
      case "FPDEL": {
        const r = await this.fixture.fpDelete(this.adminSession, Number(args[0]), CMD_TIMEOUT_EVENT);
        if (r.rc !== 0) return finish({ ok: false, code: failCodeFor("FPDEL", r.rc) });
        this._touchAdmin();
        // 协议规定 FPDEL 成功结果为空：等真实 C 删除终态后再回包，不把受理当成功。
        this.holdReply = { seq, cmd, args, startedAt: Date.now() };
        return null;
      }
      case "UNLOCK": {
        const r = await this.fixture.unlock(this.adminSession);
        if (r.rc !== 0) return finish({ ok: false, code: failCodeFor("UNLOCK", r.rc) });
        this._touchAdmin();
        return finish({ ok: true, args: [] });
      }
      case "MODE": {
        if (args.length === 1 && args[0] === "PEEK") {
          const r = await this.fixture.modeGet(this.adminSession);
          if (r.rc !== 0) return finish({ ok: false, code: mapModeRc(r.rc) });
          this._touchAdmin();
          return finish({ ok: true, args: [r.enabled ? "1" : "0"] });
        }
        const r = await this.fixture.modeSet(this.adminSession, args[1] === "1" ? 1 : 0);
        if (r.rc !== 0) return finish({ ok: false, code: mapModeRc(r.rc) });
        this._touchAdmin();
        return finish({ ok: true, args: [] });
      }
      case "TEMPPW": {
        if (args[0] === "ADD") {
          const r = await this.fixture.tempAdd(this.adminSession, args[1], Number(args[2]), Number(args[3]));
          if (r.rc !== 0) return finish({ ok: false, code: mapTempRc(r.rc) });
          this._touchAdmin();
          return finish({ ok: true, args: [] });
        }
        if (args[0] === "LIST") {
          const r = await this.fixture.tempList(this.adminSession);
          if (r.rc !== 0) return finish({ ok: false, code: mapTempRc(r.rc) });
          this._touchAdmin();
          return finish({ ok: true, args: [String(r.count)] });
        }
        if (args[0] === "CLR") {
          const r = await this.fixture.tempClr(this.adminSession);
          if (r.rc !== 0) return finish({ ok: false, code: mapTempRc(r.rc) });
          this._touchAdmin();
          return finish({ ok: true, args: [] });
        }
        if (args[0] === "DEL") {
          const r = await this.fixture.tempDel(this.adminSession, args[1]);
          if (r.rc !== 0) return finish({ ok: false, code: mapTempRc(r.rc) });
          this._touchAdmin();
          return finish({ ok: true, args: [] });
        }
        const r = await this.fixture.tempGet(this.adminSession, Number(args[0]));
        if (r.rc !== 0) return finish({ ok: false, code: mapTempRc(r.rc) });
        this._touchAdmin();
        return finish({ ok: true, args: [r.ref, String(r.expireSec), String(r.maxUses), String(r.left)] });
      }
      default:
        return finish({ ok: false, code: 7 });
    }
  }

  _adminValid() {
    if (!this.adminSession) return false;
    if (Date.now() - this.adminAt >= this.sessionMs) {
      this.adminSession = 0;
      this.fixture.sessionClear().catch(() => {});
      return false;
    }
    return true;
  }

  _touchAdmin() {
    if (this.adminSession) this.adminAt = Date.now();
  }

  async _tick() {
    if (this.closed) return;
    // 推进真实 C 时钟（每次 20 ms 模拟步进，让管理状态机/超时/回锁前进）。
    await this.fixture.advance(20);

    // 同步真实事件窗口新事件：首次 SYNC 前不主动发送，避免网关尚未请求补传就收到事件。
    if (this.synced) {
      const snap = await this.fixture.events(this.cursor);
      if (snap.code === 0) {
        for (const ev of snap.events) {
          if (ev.id <= this.cursor) continue;
          this._write(encodeWindowEvent(ev));
          this.cursor = ev.id;
        }
      }
    }

    if (this.holdReply) {
      const st = await this.fixture.adminStatus();
      if (st.active === 0) {
        const h = this.holdReply;
        this.holdReply = null;
        const code = st.lastRc === 0 ? 0 : failCodeFor(h.cmd, st.lastRc);
        const resp = code === 0 ? { ok: true, args: [] } : { ok: false, code };
        this.replyCache.set(h.seq, {
          args: JSON.stringify(h.args),
          wire: encode(h.seq, resp.ok ? "reply" : "error", h.cmd, resp.ok ? resp.args : [String(resp.code)]),
        });
        this._write(encode(h.seq, resp.ok ? "reply" : "error", h.cmd, resp.ok ? resp.args : [String(resp.code)]));
        if (resp.ok) this._touchAdmin();
      }
    }

    if (this.pending) {
      const p = this.pending;
      if (!this._adminValid()) {
        await this.fixture.sessionClear();
        this.pending = null;
        await this._sendTerminal(p.op, false, p.op === "CARDADD" ? 8 : 8);
        return;
      }
      const st = await this.fixture.adminStatus();
      if (st.active !== 0) return;
      this.pending = null;
      if (p.op === "CARDADD") {
        if (st.lastRc === 0) {
          const uid = String(st.lastUid || "").toUpperCase();
          if (/^[0-9A-F]{8}$|^[0-9A-F]{14}$|^[0-9A-F]{20}$/.test(uid)) {
            await this._sendTerminal("CARDADD", true, uid);
          } else {
            await this._sendTerminal("CARDADD", false, 2);
          }
        } else {
          await this._sendTerminal("CARDADD", false, cardFailCode(st.lastRc));
        }
      } else if (p.op === "FPADD") {
        if (st.lastRc === 0 && st.lastPage <= 999) {
          await this._sendTerminal("FPADD", true, String(st.lastPage));
        } else {
          await this._sendTerminal("FPADD", false, fpFailCode(st.lastRc));
        }
      }
      if (st.lastRc === 0) this._touchAdmin();
    }
  }

  async _sendTerminal(op, ok, detail) {
    const { id } = await this.fixture.reserveEvent();
    const args = ok ? ["OK", detail] : ["FAIL", String(detail)];
    this._write(encode(id, "event", op, args, Date.now()));
    if (id > this.cursor) this.cursor = id;
  }
}
