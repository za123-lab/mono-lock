// 05 永久回归：真实整机认证 → C 事件窗口 → SYNC 快照 → 本机 TCP → DeviceLink 网关
// → 事件去重 → 最终记录对账。
//
// 与 sim-sync-c-bridge.test.js 的区别（务必区分）：
//   - c-bridge 用 lock_event_window_bridge_fixture.c 的 RECORD/RECORD_UID 手工写入事件，
//     只验证「窗口→Node→TCP」编码/补传/去重链路；
//   - 本文件驱动 firmware/test/sim/sim_event_source.c（真实 #include lock_integ.c 的
//     整机编排 + SIM 替身），事件全部由真实固件认证裁决（PIN/卡/指纹、锁定、通知入队）
//     产生，**不手工构造任何认证成功记录**，不重复编译 lock_integ.c（由 sim_event_source
//     直接包含，避免重复符号），也不修改固件认证逻辑。
//
// 覆盖 docs/30 N2 / docs/27 §6 D1~D4 的 18 个场景，并输出可复查对账表：
//   R1 正确密码开锁 / R2 已登记卡开锁 / R3 已登记指纹开锁 /
//   R4 错误密码拒绝 / R5 陌生卡拒绝 / R6 未登记指纹拒绝 /
//   R7 持续贴卡不重复授权 / R8 授权窗口内重复认证不重复记录 /
//   R9 连续五次失败进入锁定 / R10 锁定期间正确凭证不记成功 /
//   R11 60 秒到期后首次合法认证恢复 / R12 通知入队失败不产生 UNLOCK /
//   R13 断网后产生多条事件 / R14 重连后补传全部保留事件 /
//   R15 同一批事件重复补传不重复入库 / R16 去重按设备+事件号（同毫秒不合并）/
//   R17 窗口淘汰后的游标冲突与缺口 / R18 回放期间新增事件顺序一致性。
//
// 运行：由 tools/run-lock_event_window_node.sh 统一构建并运行（Windows 经 wsl 执行 ELF）。
// 也可单独：SIM_EVENT_FIXTURE=<abs> [SIM_VIA_WSL=1] node --test server/test/sim-sync-sim-source.test.js
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import fs from "node:fs";
import path from "node:path";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { fileURLToPath } from "node:url";
import { DeviceLink } from "../src/device.js";
import {
  SimSyncDevice,
  DeviceEventDeduper,
  normalizeWindowEvent,
} from "../src/sim-sync.js";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const DEVICE_ID = "lock-05";
const WSL_DISTRO = process.env.SIM_WSL_DISTRO || "Ubuntu-24.04";

/** 已登记演示卡 A/B/C/D（与固件 lock_demo_config 一致，非密钥）。 */
const CARD_A = "936A6516";
const CARD_B = "533A5816";
const CARD_STRANGER = "11223344";

function fixturePath() {
  if (process.env.SIM_EVENT_FIXTURE) return process.env.SIM_EVENT_FIXTURE;
  const name = process.platform === "win32" ? "sim_event_source.exe" : "sim_event_source";
  return path.join(ROOT, "firmware", "build", "sim", name);
}

const fixtureReady = fs.existsSync(fixturePath());

/** 跨环境启动：Windows + SIM_VIA_WSL=1 时经 wsl 执行 Linux ELF（见 tools/sim-wsl-spawn-preload.cjs 同源思路）。 */
function spawnSim(exe, args) {
  const opts = { stdio: ["pipe", "pipe", "pipe"], windowsHide: true };
  if (process.platform === "win32" && process.env.SIM_VIA_WSL === "1") {
    const abs = path.isAbsolute(exe) ? exe : path.resolve(ROOT, exe);
    let rel = path.relative(ROOT, abs).split(path.sep).join("/");
    if (!rel.startsWith("../")) rel = "./" + rel;
    return spawn("wsl", ["-d", WSL_DISTRO, "--", rel, ...(args || [])], {
      ...opts,
      cwd: ROOT,
    });
  }
  return spawn(exe, args || [], opts);
}

/**
 * 在同一 C 模拟器进程实例上提供 syncSnapshot/stat/subscribe，并驱动真实认证输入。
 * 命令全部解析 sim_event_source.c 的 stdio 协议（#C 控制行 + 事件 JSON 行）。
 */
class SimEventProcess {
  constructor(exe = fixturePath()) {
    if (!fs.existsSync(exe)) {
      throw new Error(`sim_event_source missing: ${exe} (run tools/run-sim-event-replay.sh)`);
    }
    this.exe = exe;
    this.proc = spawnSim(exe, []);
    this.buf = "";
    this.lines = [];
    this.waiters = [];
    this.listeners = new Set();
    this.stderr = "";
    this.exit = null;
    this.chain = Promise.resolve();
    this.pushCursor = 0;      // 已向订阅者推送的最大事件号
    this.injectOnce = null;   // 回放期间一次性注入钩子（场景 18）
    this.proc.stdout.setEncoding("utf8");
    this.proc.stderr.setEncoding("utf8");
    this.proc.stdout.on("data", (c) => this._onData(c));
    this.proc.stderr.on("data", (c) => { this.stderr += c; });
    this.proc.on("exit", (code, signal) => {
      this.exit = { code, signal };
      for (const w of this.waiters.splice(0)) {
        w.reject(new Error(`sim_event_source exited (${code}/${signal}): ${this.stderr}`));
      }
    });
  }

  get alive() { return this.exit === null; }
  get listenerCount() { return this.listeners.size; }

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

  _readRaw(timeoutMs = 8000) {
    if (this.lines.length) return Promise.resolve(this.lines.shift());
    return new Promise((resolve, reject) => {
      const w = {
        resolve: (l) => { clearTimeout(t); resolve(l); },
        reject: (e) => { clearTimeout(t); reject(e); },
      };
      const t = setTimeout(() => {
        const idx = this.waiters.indexOf(w);
        if (idx >= 0) this.waiters.splice(idx, 1);
        reject(new Error(`sim_event_source timeout; stderr=${this.stderr.slice(-500)}`));
      }, timeoutMs);
      this.waiters.push(w);
    });
  }

  _write(text) {
    if (!this.alive) throw new Error(`sim_event_source not running: ${this.stderr.slice(-500)}`);
    this.proc.stdin.write(`${text}\n`);
  }

  /** 串行执行一段「写多行 + 读多行」的临界区，避免与其它命令交错。 */
  _run(fn) {
    const p = this.chain.then(fn, fn);
    this.chain = p.then(() => {}, () => {});
    return p;
  }

  // ---- EventSource 接口 ----
  async syncSnapshot(afterId) {
    return this._run(async () => {
      this._write(`SYNC ${afterId}`);
      const ctl = JSON.parse((await this._readRaw()).slice(3));
      if (ctl.code !== 0) {
        // 回放期间注入也允许（CONFLICT 分支无需注入）。
        const gap = ctl.code === 10 ? { from: ctl.gapFrom, to: ctl.gapTo } : null;
        return { code: ctl.code, count: 0, events: [], ...(gap ? { gap } : {}) };
      }
      const events = [];
      for (let i = 0; i < ctl.count; i++) {
        const ev = JSON.parse(await this._readRaw());
        normalizeWindowEvent(ev); // 严格校验，字段非法立即失败
        events.push(ev);
      }
      if (this.injectOnce) {
        const fn = this.injectOnce;
        this.injectOnce = null;
        const baseId = events.length ? events[events.length - 1].id : afterId;
        await fn(this, baseId); // 回放中途注入真实认证产生的新事件
      }
      return { code: 0, count: events.length, events };
    });
  }

  async stat() {
    const ctl = await this._cmd("STAT");
    return { state: ctl.state, cards: ctl.cards, fps: ctl.fps };
  }

  subscribe(listener) {
    this.listeners.add(listener);
    return () => this.listeners.delete(listener);
  }

  // ---- 驱动真实认证输入（每条命令后把新事件推给订阅者，模拟在线实时推送）----
  async _cmd(text) {
    return this._run(async () => {
      this._write(text);
      const line = await this._readRaw();
      if (!line.startsWith("#C ")) throw new Error(`unexpected control line: ${line}`);
      return JSON.parse(line.slice(3));
    });
  }

  async _pump() {
    if (this.listeners.size === 0) return; // 离线：无订阅者，保持游标不推送
    const snap = await this.syncSnapshot(this.pushCursor);
    if (snap.code !== 0) return;
    for (const ev of snap.events) {
      if (ev.id <= this.pushCursor) continue;
      this.pushCursor = ev.id;
      for (const l of [...this.listeners]) l(ev);
    }
  }

  /** 关门并等去抖稳定：整机门久开 5 s 阈值下，认证用例保持门关，避免久开告警占用事件号。 */
  async closeDoor() {
    const r = await this._cmd("DOOR 1");
    if (r.ok !== 1) throw new Error(`DOOR 1 failed: ${JSON.stringify(r)}`);
    await this._cmd("ADVANCE 100");
  }

  /** 把推送基线对齐到当前窗口末尾，避免连接后把历史事件当实时重复推送。 */
  async prime() {
    const snap = await this.syncSnapshot(0);
    this.pushCursor = snap.events.length ? snap.events[snap.events.length - 1].id : 0;
  }

  async advance(ms) { await this._cmd(`ADVANCE ${ms}`); await this._pump(); }
  async type(digits) { await this._cmd(`TYPE ${digits}`); await this._pump(); }
  async card(hex) { await this._cmd(`CARD ${hex}`); await this._pump(); }
  async cardRemove() { await this._cmd("CARDREMOVE"); await this._pump(); }
  async finger(kind) { await this._cmd(`FINGER ${kind}`); await this._pump(); }
  async fingerPage(page) { await this._cmd(`FINGERPAGE ${page}`); await this._pump(); }
  async notifyFail(fail) { return this._cmd(`NOTIFYFAIL ${fail}`); }
  async counts() { return this._cmd("COUNTS"); }
  async locked() { return this._cmd("LOCKED?"); }

  /** 回放期间注入：在已持有 _run 的 syncSnapshot 临界区内直接执行底层写读。 */
  async _injectFingerFailPush(baseId) {
    this._write("FINGER fail");
    await this._readRaw();
    this._write("ADVANCE 50");
    await this._readRaw();
    this._write(`SYNC ${baseId}`);
    const ctl = JSON.parse((await this._readRaw()).slice(3));
    if (ctl.code === 0) {
      for (let i = 0; i < ctl.count; i++) {
        const ev = JSON.parse(await this._readRaw());
        if (ev.id <= baseId) continue;
        this.pushCursor = ev.id;
        for (const l of [...this.listeners]) l(ev);
      }
    }
  }

  async dispose() {
    if (this.exit) return;
    try { this.proc.stdin.write("QUIT\n"); } catch { /* 已退出 */ }
    await new Promise((resolve) => {
      const t = setTimeout(() => { try { this.proc.kill(); } catch { /* */ } resolve(); }, 1200);
      this.proc.once("exit", () => { clearTimeout(t); resolve(); });
    });
  }
}

async function waitFor(fn, label = "condition", timeout = 12000) {
  const start = Date.now();
  while (!fn()) {
    if (Date.now() - start > timeout) throw new Error(`timeout waiting for ${label}`);
    await new Promise((r) => setTimeout(r, 5));
  }
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function startGateway(cursor = 0) {
  const link = new DeviceLink({
    mock: true,
    tcpPort: 0,
    host: "127.0.0.1",
    deviceId: DEVICE_ID,
    cursor,
    pingMs: 60000,
    deviceSilenceMs: 120000,
    timeSyncMs: 3600000,
    cmdTimeoutMs: 1500,
    cmdRetries: 0,
    syncTimeoutMs: 8000,
    sessionMs: 300000,
  });
  await link.start();
  const port = link.server.address().port;
  const events = [];
  const gw = { link, port, events, statArgs: null };
  link.on("event", (frame) => {
    events.push({ id: frame.seq, kind: frame.kind, cmd: frame.cmd, args: frame.args, ts: frame.ts, payload: frame.payload });
  });
  link.on("stat", (args) => { gw.statArgs = args.map(Number); });
  return gw;
}

async function connectDevice(port, source) {
  const socket = net.createConnection({ host: "127.0.0.1", port });
  await once(socket, "connect");
  const logs = [];
  const dev = new SimSyncDevice({
    socket,
    deviceId: DEVICE_ID,
    firmware: "0.4.0-replay",
    source,
    onLog: (level, msg) => logs.push({ level, msg }),
  });
  dev.start();
  await waitFor(() => dev.helloDone, "HELLO reply");
  await source.closeDoor(); // 门磁归位（关门 + 去抖），避免 5 s 门久开告警混入认证用例
  await source.prime(); // 连接成功后对齐实时推送基线
  return { socket, dev, logs };
}

/* ================================================================== */
/* 对账表：每个用例记录一行，最终输出可复查 TSV                         */
/* ================================================================== */
const reconcileRows = [];
function recordRow(row) { reconcileRows.push(row); }

function recountSnapshot(counts, gw, deduper) {
  return {
    notify: counts.notify,
    ok: counts.ok,
    deny: counts.deny,
    events: counts.events,
    recv: gw ? gw.events.length : 0,
    dedup: deduper ? deduper.size : 0,
  };
}

/* ================================================================== */
/* R1~R6 三类开锁成功 + 三类拒绝（同一真实进程，事件号连续）             */
/* ================================================================== */
test("R1-R6 真实认证：正确密码/已登记卡/已登记指纹开锁，错误密码/陌生卡/未登记指纹拒绝",
  { skip: fixtureReady ? false : "sim_event_source not built; run tools/run-sim-event-replay.sh" },
  async () => {
    const c = new SimEventProcess();
    const gw = await startGateway(0);
    const deduper = new DeviceEventDeduper();
    let dev;
    try {
      ({ dev } = await connectDevice(gw.port, c));
      await waitFor(() => gw.link.ready, "ready");

      // R4 错误密码 → DENY（fail=1），等状态回 IDLE
      await c.type("111111");
      await c.advance(2300);
      // R5 陌生卡 → DENY（fail=2）
      await c.card(CARD_STRANGER);
      await c.advance(200);
      await c.cardRemove();
      await c.advance(300);
      // R6 未登记指纹页 1 → DENY（fail=3）
      await c.fingerPage(1);
      await c.advance(2300);
      // R1 正确密码 → UNLOCK
      await c.type("123456");
      await c.advance(100);
      await c.advance(5100); // 授权窗口过期
      // R2 已登记卡 → UNLOCK
      await c.card(CARD_A);
      await c.advance(200);
      await c.advance(5100);
      await c.cardRemove();
      await c.advance(300);
      // R3 已登记指纹（页 0）→ UNLOCK
      await c.finger("ok");
      await c.advance(100);

      const counts = await c.counts();
      assert.equal(counts.ok, 3, "3 次真实开锁 UNLOCK 事件");
      assert.equal(counts.deny, 3, "3 次真实拒绝 DENY 事件");
      assert.equal(counts.notify, 3, "3 次真实开锁通知");
      assert.equal(counts.events, 6, "事件窗口 6 条");

      await waitFor(() => gw.events.length === 6, "gateway receives 6 real events");
      // 补传：同 id 全部入 deduper，去重后仍 6 条（成功事件数==通知数）
      for (const e of gw.events) assert.equal(deduper.accept(DEVICE_ID, e.id), true);
      assert.equal(deduper.size, 6);

      const unlocks = gw.events.filter((e) => e.cmd === "UNLOCK");
      const denies = gw.events.filter((e) => e.cmd === "DENY");
      assert.equal(unlocks.length, 3);
      assert.equal(denies.length, 3);
      // 方法保真：R1 PIN / R2 卡 R / R3 指纹 F
      assert.deepEqual(unlocks.map((e) => e.args[0]), ["P", "R", "F"]);
      // DENY 不携带输入值：args 不含卡号，payload 不含 uid / 指纹页号
      for (const d of denies) {
        assert.ok(!d.args.includes(CARD_STRANGER), "DENY 不得携带卡号");
        assert.ok(!("uid" in d.payload) && !("credentialRef" in d.payload),
          "DENY payload 不得含 uid/指纹页号等输入引用");
      }
      // 成功刷卡事件必须保留与「已登记模拟卡输入」严格相等的 UID（前导零、字节序不变；
      // 01 UID 修复后由此断言防止回退为全零）。演示卡未绑定人员，personId=0、协议省略 userId。
      for (const u of unlocks.filter((e) => e.args[0] === "R")) {
        assert.equal(u.payload.uid, CARD_A, "R 成功事件 UID 必须等于已登记卡输入（前导零/字节序不变）");
        assert.ok(u.payload.userId === undefined || Number.isInteger(u.payload.userId),
          "R 成功事件人员归属保真（未绑定省略、已绑定为整数）");
      }
      assert.equal(gw.link.lastEvent, 6);
      assert.equal(gw.link.syncError, null);

      recordRow({
        场景: "R1-R6 三类开锁+三类拒绝",
        notify: counts.notify, ok: counts.ok, deny: counts.deny, events: counts.events,
        recv: gw.events.length, dedup: deduper.size, replayNew: 0,
        预期: "UNLOCK=3,DENY=3,成功事件数==通知数=3",
        实际: `UNLOCK=${unlocks.length},DENY=${denies.length},ok=${counts.ok},notify=${counts.notify}`,
      });
    } finally {
      dev?.close();
      gw.link.stop();
      await c.dispose();
    }
  });

/* ================================================================== */
/* R7~R8 持续贴卡不重复 + 授权窗口内重复认证不重复记录                   */
/* ================================================================== */
test("R7-R8 持续贴卡不重复授权；授权窗口内重复正确认证不新增 UNLOCK 记录",
  { skip: fixtureReady ? false : "sim_event_source not built; run tools/run-sim-event-replay.sh" },
  async () => {
    const c = new SimEventProcess();
    const gw = await startGateway(0);
    const deduper = new DeviceEventDeduper();
    let dev;
    try {
      ({ dev } = await connectDevice(gw.port, c));
      await waitFor(() => gw.link.ready, "ready");

      // 首次密码开锁
      await c.type("123456");
      await c.advance(100);
      const after1 = await c.counts();
      assert.equal(after1.ok, 1);
      // R8 窗口内再次提交正确密码：被忽略，不写事件、不续期
      await c.type("123456");
      await c.advance(100);
      const afterRepeat = await c.counts();
      assert.equal(afterRepeat.ok, 1, "窗口内重复认证不新增 UNLOCK");
      assert.equal(afterRepeat.events, 1, "窗口内重复认证不写事件");
      assert.equal(afterRepeat.attempts, 2, "仍记为一次尝试");

      // 过期后贴卡 → 开锁
      await c.advance(5100);
      await c.card(CARD_A);
      await c.advance(200);
      // R7 持续贴卡 3s 不重复授权
      await c.advance(3000);
      const afterCard = await c.counts();
      assert.equal(afterCard.ok, 2, "首次贴卡开锁 1 次");
      assert.equal(afterCard.events, 2, "持续贴卡不新增事件");
      await c.cardRemove();
      await c.advance(300);

      // 移开再贴：同一已登记卡移开并等待窗口过期后，重新贴上应再次开锁一次
      await c.advance(5100);
      await c.card(CARD_A);
      await c.advance(200);
      const afterRelink = await c.counts();
      assert.equal(afterRelink.ok, 3, "移开再贴可再次开锁一次");
      await c.cardRemove();
      await c.advance(300);

      await waitFor(() => gw.events.length === 3, "gateway receives 3 events");
      for (const e of gw.events) assert.equal(deduper.accept(DEVICE_ID, e.id), true);
      assert.equal(deduper.size, 3);
      assert.equal(gw.events.filter((e) => e.cmd === "UNLOCK").length, 3);

      recordRow({
        场景: "R7-R8 持续贴卡/窗口内重复认证/移开再贴",
        notify: afterRelink.notify, ok: afterRelink.ok, deny: afterRelink.deny, events: afterRelink.events,
        recv: gw.events.length, dedup: deduper.size, replayNew: 0,
        预期: "窗口内重复不新增；持续贴卡不重复；移开再贴可再次开锁；UNLOCK=3",
        实际: `UNLOCK=${gw.events.filter((e) => e.cmd === "UNLOCK").length},events=${afterRelink.events}`,
      });
    } finally {
      dev?.close();
      gw.link.stop();
      await c.dispose();
    }
  });

/* ================================================================== */
/* R9~R11 五次失败锁定 + 锁定期正确凭证不记成功 + 到期恢复               */
/* ================================================================== */
test("R9-R11 连续五次失败进入锁定；锁定期正确密码不记 UNLOCK；60s 到期后首次合法认证恢复",
  { skip: fixtureReady ? false : "sim_event_source not built; run tools/run-sim-event-replay.sh" },
  async () => {
    const c = new SimEventProcess();
    const gw = await startGateway(0);
    const deduper = new DeviceEventDeduper();
    let dev;
    try {
      ({ dev } = await connectDevice(gw.port, c));
      await waitFor(() => gw.link.ready, "ready");

      for (let i = 0; i < 5; i++) { await c.type("111111"); await c.advance(2300); }
      const lockedInfo = await c.locked();
      assert.equal(lockedInfo.locked, 1, "五次失败进入锁定");
      const after5 = await c.counts();
      assert.equal(after5.ok, 0, "锁定前无 UNLOCK");
      assert.equal(after5.deny, 5);
      assert.equal(after5.fail, 5);
      assert.equal(after5.state, 3, "LOCKOUT");

      // R10 锁定期正确密码：不记 UNLOCK（记 DENY），不续期不扣失败
      await c.type("123456");
      await c.advance(300);
      const lockedAttempt = await c.counts();
      assert.equal(lockedAttempt.ok, 0, "锁定期间正确密码不记成功 UNLOCK");
      assert.equal(lockedAttempt.notify, 0, "锁定期间无开锁通知");
      assert.equal(lockedAttempt.fail, 5, "锁定期间不重复扣失败");
      assert.equal(lockedAttempt.state, 3);
      assert.equal(lockedAttempt.events, 6, "锁定期正确凭证记一条 DENY");

      // R11 到期后首次合法认证恢复并只新增一次 UNLOCK
      await c.advance(60000);
      const afterExpire = await c.locked();
      assert.equal(afterExpire.locked, 0, "60s 到期解锁");
      await c.type("123456");
      await c.advance(300);
      const afterRecover = await c.counts();
      assert.equal(afterRecover.ok, 1, "到期后首次合法认证新增一次 UNLOCK");
      assert.equal(afterRecover.notify, 1);
      assert.equal(afterRecover.state, 1);

      await waitFor(() => gw.events.length === 7, "gateway receives 7 events");
      for (const e of gw.events) assert.equal(deduper.accept(DEVICE_ID, e.id), true);
      assert.equal(deduper.size, 7);
      assert.equal(gw.events.filter((e) => e.cmd === "UNLOCK").length, 1, "全程仅到期后一次 UNLOCK");
      // 锁定期/拒绝的 TCP DENY 不得泄露 UID、指纹页号或输入值
      for (const d of gw.events.filter((e) => e.cmd === "DENY")) {
        assert.ok(!("uid" in d.payload) && !("credentialRef" in d.payload),
          "锁定期/拒绝 DENY 不得含输入引用");
      }

      recordRow({
        场景: "R9-R11 五次锁定/锁定期正确凭证/到期恢复",
        notify: afterRecover.notify, ok: afterRecover.ok, deny: afterRecover.deny, events: afterRecover.events,
        recv: gw.events.length, dedup: deduper.size, replayNew: 0,
        预期: "锁定前0，锁定期0，到期后1；deny=6",
        实际: `全程UNLOCK=${gw.events.filter((e) => e.cmd === "UNLOCK").length},events=${afterRecover.events}`,
      });
    } finally {
      dev?.close();
      gw.link.stop();
      await c.dispose();
    }
  });

/* ================================================================== */
/* R12 通知入队失败不产生 UNLOCK（通知失败保持待机、成功计数为零）*/
/* ================================================================== */
test("R12 通知入队失败不产生 UNLOCK 事件，成功计数与状态同步回滚",
  { skip: fixtureReady ? false : "sim_event_source not built; run tools/run-sim-event-replay.sh" },
  async () => {
    const c = new SimEventProcess();
    const gw = await startGateway(0);
    const deduper = new DeviceEventDeduper();
    let dev;
    try {
      ({ dev } = await connectDevice(gw.port, c));
      await waitFor(() => gw.link.ready, "ready");

      await c.notifyFail(1);
      await c.type("123456");
      await c.advance(300);
      const counts = await c.counts();
      await c.notifyFail(0);

      // 05 职责：事件窗口不得记 UNLOCK
      assert.equal(counts.ok, 0, "通知入队失败不记 UNLOCK 事件");
      assert.equal(counts.deny, 1, "记一条 DENY");
      assert.equal(counts.notify, 0, "无真实开锁通知");
      // 01 已修（023b108）：通知失败回滚认证状态、成功计数不虚增；本测试从待机开始，应回待机。
      assert.equal(counts.integOk, 0, "通知失败时成功计数为零");
      assert.equal(counts.state, 0, "本测试从待机开始，通知失败后应回到待机（IDLE）");

      await waitFor(() => gw.events.length === 1, "gateway receives 1 deny");
      assert.equal(gw.events[0].cmd, "DENY", "TCP 层只发送 DENY");
      assert.ok(!("uid" in gw.events[0].payload) && !("credentialRef" in gw.events[0].payload),
        "通知失败 DENY 不得含输入引用");
      for (const e of gw.events) assert.equal(deduper.accept(DEVICE_ID, e.id), true);

      recordRow({
        场景: "R12 通知入队失败",
        notify: counts.notify, ok: counts.ok, deny: counts.deny, events: counts.events,
        recv: gw.events.length, dedup: deduper.size, replayNew: 0,
        预期: "成功事件数0==通知数0；仅1条DENY（integOk=0,state=IDLE）",
        实际: `ok=${counts.ok},notify=${counts.notify},integOk=${counts.integOk},state=${counts.state}`,
      });
    } finally {
      dev?.close();
      gw.link.stop();
      await c.dispose();
    }
  });

/* ================================================================== */
/* R13~R16 断网多条 + 重连补传全部 + 重复补传不重复入库 + 同毫秒不同号   */
/* ================================================================== */
test("R13-R16 断网产生多条事件；重连补传全部；重复补传不重复入库；去重按设备+事件号",
  { skip: fixtureReady ? false : "sim_event_source not built; run tools/run-sim-event-replay.sh" },
  async () => {
    const c = new SimEventProcess();
    const deduper = new DeviceEventDeduper();
    let gw1;
    let gw2;
    let gw3;
    let dev;
    try {
      // 先连一次并立刻断开，模拟断网起点（此时窗口为空）。
      gw1 = await startGateway(0);
      let first = await connectDevice(gw1.port, c);
      dev = first.dev;
      await waitFor(() => gw1.link.ready, "initial ready");
      assert.equal(gw1.events.length, 0);
      dev.close();
      dev = null;
      await waitFor(() => !gw1.link.alive && !gw1.link.online, "gateway offline");
      gw1.link.stop();

      // 离线期间产生多条真实事件（3 次开锁，中间等窗口过期）。
      await c.type("123456");
      await c.advance(5100);
      await c.card(CARD_A);
      await c.advance(200);
      await c.advance(5100);
      await c.cardRemove();
      await c.advance(300);
      await c.finger("ok");
      await c.advance(100);
      const offline = await c.counts();
      assert.equal(offline.ok, 3, "离线期间 3 次开锁事件");
      assert.equal(c.alive, true, "断网期间 C 进程继续");

      // R14 重连：游标 0 补传全部 3 条
      gw2 = await startGateway(0);
      ({ dev } = await connectDevice(gw2.port, c));
      await waitFor(() => gw2.link.ready, "reconnect ready");
      assert.deepEqual(gw2.events.map((e) => e.id), [1, 2, 3], "重连补传全部保留事件");
      assert.equal(gw2.events.filter((e) => e.cmd === "UNLOCK").length, 3);
      for (const e of gw2.events) assert.equal(deduper.accept(DEVICE_ID, e.id), true);
      assert.equal(deduper.size, 3);
      dev.close();
      dev = null;
      await waitFor(() => !gw2.link.online, "offline again");
      gw2.link.stop();

      // R15 第二个网关游标 0：同一批事件重复回放 → 不重复入库（新增 0）
      gw3 = await startGateway(0);
      ({ dev } = await connectDevice(gw3.port, c));
      await waitFor(() => gw3.link.ready, "replay ready");
      assert.deepEqual(gw3.events.map((e) => e.id), [1, 2, 3], "同批事件再次回放");
      // accept()：首次接受返回 true、重复返回 false；"新增记录数" = 首次接受数，应为 0。
      let replayNew = 0;
      for (const e of gw3.events) if (deduper.accept(DEVICE_ID, e.id)) replayNew++;
      assert.equal(replayNew, 0, "重复补传不新增记录");
      assert.equal(deduper.size, 3);

      // R15 真实持久化对账：Protocol.handleEvent → Store.flush → 重新加载 Store。
      // 首轮写入 3 条；同批事件重复回放重载后仍 3 条、事件号一致、新增广播 0。
      // 使用系统临时目录，用后清理，不落仓库。
      const fsp = await import("node:fs/promises");
      const os = await import("node:os");
      const { Store } = await import("../src/store.js");
      const { Protocol } = await import("../src/protocol.js");
      const storeDir = await fsp.mkdtemp(path.join(os.tmpdir(), "qa-store-"));
      try {
        const mkDevice = () => ({
          cfg: { deviceId: DEVICE_ID },
          stat: { state: 0, cards: null, fps: null, at: 0 },
          state() { return {}; },
        });
        let firstCount = null;
        let replayCount = null;
        let replayBroadcast = null;
        for (const [idx, replay] of [gw2, gw3].entries()) {
          const store = await new Store(storeDir, { maxRecords: 2000 }).init();
          const sent = [];
          const protocol = new Protocol(store, mkDevice(), (msg) => sent.push(msg));
          const before = store.records.length;
          for (const e of replay.events) {
            protocol.handleEvent({ name: e.cmd, args: e.args, ts: e.ts, seq: e.id });
          }
          await store.flush();
          const reloaded = await new Store(storeDir, { maxRecords: 2000 }).init();
          const ids = reloaded.records.map((r) => r.eventId);
          assert.deepEqual(ids, [1, 2, 3], "落盘重载后事件号一致");
          if (idx === 0) firstCount = reloaded.records.length;
          else { replayCount = reloaded.records.length; replayBroadcast = sent.length; }
          assert.equal(before, idx === 0 ? 0 : 3, "重载 Store 后已有事件数");
        }
        assert.equal(firstCount, 3, "首轮真实入库 3 条");
        assert.equal(replayCount, 3, "重复回放重载后仍 3 条（事件号一致）");
        assert.equal(replayBroadcast, 0, "重复回放新增广播 0");
      } finally {
        await fsp.rm(storeDir, { recursive: true, force: true }).catch(() => {});
      }

      // R16 去重按设备+事件号：同毫秒不同事件号均保留（不按时间合并）。
      // 真实整机源无 RTC（timeTrusted=false），网关 ts 恒为 0，不能作为“同毫秒”证据，
      // 故此处不使用网关 ts。改为：(a) 真实源事件号唯一且去重全保留；
      // (b) 用两条 occurredMs 相同的受控合法事件，经 normalizeWindowEvent 校验后交
      //     DeviceEventDeduper 与 Store.addRecord，验证均作为独立记录保留（窗口/去重级证据，
      //     等价 C-B2 的同毫秒不同事件号语义，不以 ts=0 冒充同毫秒）。
      assert.equal(new Set(gw3.events.map((e) => e.id)).size, gw3.events.length, "真实源事件号唯一");
      assert.equal(deduper.size, gw3.events.length, "真实源去重后全部保留");
      assert.ok(gw3.events.every((e) => e.ts === 0), "真实源无 RTC：网关 ts 恒 0（不据此声称同毫秒）");
      const SAME_MS = 1798761600000;
      const evA = normalizeWindowEvent(
        { id: 900001, occurredMs: SAME_MS, kind: "UNLOCK", method: "P", personId: 42, result: "ok", timeTrusted: true });
      const evB = normalizeWindowEvent(
        { id: 900002, occurredMs: SAME_MS, kind: "DENY", method: "P", personId: 0, result: "deny", timeTrusted: true });
      assert.equal(evA.occurredMs, SAME_MS);
      assert.equal(evB.occurredMs, SAME_MS, "两条事件发生毫秒相同");
      assert.notEqual(evA.id, evB.id, "事件号不同");
      const sameMsDeduper = new DeviceEventDeduper();
      assert.equal(sameMsDeduper.accept(DEVICE_ID, evA.id), true);
      assert.equal(sameMsDeduper.accept(DEVICE_ID, evB.id), true);
      assert.equal(sameMsDeduper.size, 2, "同毫秒不同事件号均作为独立事件保留");
      assert.equal(sameMsDeduper.accept(DEVICE_ID, evA.id), false, "重复回放同号仍去重");
      assert.equal(sameMsDeduper.accept(DEVICE_ID, evB.id), false);
      assert.equal(sameMsDeduper.size, 2, "重复回放后仍 2 条");
      const r16Dir = await fsp.mkdtemp(path.join(os.tmpdir(), "qa-store16-"));
      try {
        const r16store = await new Store(r16Dir, { maxRecords: 2000 }).init();
        const base = { ts: SAME_MS, deviceId: DEVICE_ID, method: "P" };
        assert.equal(r16store.addRecord({ ...base, eventId: evA.id, kind: "UNLOCK", result: "ok" }), true);
        assert.equal(r16store.addRecord({ ...base, eventId: evB.id, kind: "DENY", result: "deny" }), true);
        assert.equal(r16store.records.length, 2, "同毫秒不同事件号在 Store 中均入库");
        assert.equal(r16store.addRecord({ ...base, eventId: evA.id, kind: "UNLOCK", result: "ok" }), false, "同号重复不再入库");
        assert.equal(r16store.records.length, 2);
      } finally {
        await fsp.rm(r16Dir, { recursive: true, force: true }).catch(() => {});
      }

      recordRow({
        场景: "R13-R16 断网/重连补传/重复去重",
        notify: offline.notify, ok: offline.ok, deny: offline.deny, events: offline.events,
        recv: gw2.events.length, dedup: deduper.size, replayNew,
        预期: "离线3条全补传；重复回放新增0；去重后3；同毫秒不同号均保留",
        实际: `补传recv=${gw2.events.length},replayNew=${replayNew},dedup=${deduper.size},sameMs=${sameMsDeduper.size}`,
      });
    } finally {
      dev?.close();
      gw1?.link.stop();
      gw2?.link.stop();
      gw3?.link.stop();
      await c.dispose();
    }
  });

/* ================================================================== */
/* R17 窗口淘汰后的游标冲突与缺口（真实认证填满 64 窗口）               */
/* ================================================================== */
test("R17 真实认证填满 64 窗口淘汰后：游标冲突 CONFLICT + 缺口；afterId=0 重拉保留 64 条",
  { skip: fixtureReady ? false : "sim_event_source not built; run tools/run-sim-event-replay.sh" },
  async () => {
    const c = new SimEventProcess();
    let gw1;
    let gw2;
    let dev;
    try {
      // 真实认证路径制造 70 条事件：5 次错误进入锁定，锁定期内 65 次未命中指纹（每条 DENY）
      for (let i = 0; i < 5; i++) { await c.type("111111"); await c.advance(2300); }
      for (let i = 0; i < 65; i++) { await c.finger("fail"); await c.advance(50); }
      const filled = await c.counts();
      assert.equal(filled.events, 64, "窗口淘汰后保留 64 条");
      assert.equal(filled.attempts, 70, "共 70 次真实认证");
      assert.equal(filled.ok, 0, "全部为拒绝，无成功事件");

      // 游标 2 早于已淘汰事件 1..6 → CONFLICT + 缺口 3..6
      gw1 = await startGateway(2);
      const first = await connectDevice(gw1.port, c);
      dev = first.dev;
      await waitFor(() => dev.stats.conflicts === 1, "device reports conflict");
      await sleep(50);
      assert.equal(dev.ready, false);
      assert.equal(gw1.link.ready, false);
      assert.equal(gw1.link.syncError, "CONFLICT");
      assert.equal(gw1.events.length, 0, "CONFLICT 不发送任何事件");
      assert.deepEqual(dev.lastConflict, { afterId: 2, from: 3, to: 6 }, "缺口 3..6");
      const conflictInfo = { ...dev.lastConflict };
      dev.close();
      dev = null;
      await waitFor(() => !gw1.link.online, "gw1 offline");
      gw1.link.stop();

      // afterId=0 重拉：返回当前保留的 7..70 共 64 条（全部真实 DENY）
      gw2 = await startGateway(0);
      const second = await connectDevice(gw2.port, c);
      dev = second.dev;
      await waitFor(() => gw2.link.ready, "ready after afterId=0", 15000);
      assert.equal(gw2.events.length, 64);
      assert.deepEqual(gw2.events.map((e) => e.id), Array.from({ length: 64 }, (_, i) => i + 7));
      assert.ok(gw2.events.every((e) => e.cmd === "DENY"), "保留的 64 条全部真实 DENY");
      assert.equal(dev.stats.conflicts, 0);
      assert.equal(gw2.link.syncError, null);

      recordRow({
        场景: "R17 窗口淘汰/游标冲突",
        notify: filled.notify, ok: filled.ok, deny: filled.deny, events: filled.events,
        recv: gw2.events.length, dedup: gw2.events.length, replayNew: 0,
        预期: "CONFLICT gap3..6；afterId=0重拉64条(7..70)全DENY",
        实际: `冲突gap=${JSON.stringify(conflictInfo)},重拉=${gw2.events.length}`,
      });
    } finally {
      dev?.close();
      gw1?.link.stop();
      gw2?.link.stop();
      await c.dispose();
    }
  });

/* ================================================================== */
/* R18 回放期间新增事件顺序一致性                                       */
/* ================================================================== */
test("R18 回放期间新增真实事件按事件号升序追加，顺序一致",
  { skip: fixtureReady ? false : "sim_event_source not built; run tools/run-sim-event-replay.sh" },
  async () => {
    const c = new SimEventProcess();
    const gw = await startGateway(0);
    let dev;
    try {
      // 先制造 2 条真实事件（两条未命中指纹 → 2 条 DENY，fail=2 未锁定）。
      await c.finger("fail");
      await c.advance(50);
      await c.finger("fail");
      await c.advance(50);
      const pre = await c.counts();
      assert.equal(pre.events, 2);

      // 连接后，在首次 SYNC 回放中途注入第 3 条真实事件（未命中指纹）。
      c.injectOnce = (src, baseId) => src._injectFingerFailPush(baseId);
      ({ dev } = await connectDevice(gw.port, c));
      await waitFor(() => gw.link.ready, "ready with inject");
      await waitFor(() => gw.events.length === 3, "gateway receives 2 snapshot + 1 live");

      assert.deepEqual(gw.events.map((e) => e.id), [1, 2, 3], "回放 1,2 后按序追加 3");
      assert.equal(gw.link.syncError, null);

      recordRow({
        场景: "R18 回放期间新增事件顺序",
        notify: pre.notify, ok: pre.ok, deny: pre.deny, events: pre.events,
        recv: gw.events.length, dedup: gw.events.length, replayNew: 0,
        预期: "回放1,2期间新增3，最终顺序1,2,3",
        实际: `收到顺序=${gw.events.map((e) => e.id).join(",")}`,
      });
    } finally {
      dev?.close();
      gw.link.stop();
      await c.dispose();
    }
  });

/* ================================================================== */
/* 对账表汇总输出（可复查 TSV）                                        */
/* ================================================================== */
test("对账表：真实整机事件回放（成功事件数==通知数；重复补传不新增入库）",
  { skip: fixtureReady ? false : "sim_event_source not built; run tools/run-lock_event_window_node.sh" },
  () => {
  const outDir = path.join(ROOT, "firmware", "build", "sim");
  fs.mkdirSync(outDir, { recursive: true });
  const cols = ["场景", "notify", "ok", "deny", "events", "recv", "dedup", "replayNew", "预期", "实际"];
  const header = ["测试场景", "实际成功开锁通知次数", "固件成功事件数", "固件拒绝事件数",
    "事件窗口记录数", "网关接收数", "去重后记录数", "重复回放后新增记录数", "预期结果", "实际结果"];
  const lines = [header.join("\t")];
  for (const r of reconcileRows) lines.push(cols.map((k) => String(r[k] ?? "")).join("\t"));
  const tsv = lines.join("\n") + "\n";
  const file = path.join(outDir, "event-replay-reconcile.tsv");
  fs.writeFileSync(file, tsv, "utf8");

  // 控制台可复查输出
  // eslint-disable-next-line no-console
  console.log("\n[对账表 event-replay-reconcile.tsv]\n" + tsv);

  // 每行自洽核对：成功事件数 == 成功开锁通知次数
  for (const r of reconcileRows) {
    assert.equal(r.ok, r.notify, `场景「${r.场景}」成功事件数应等于成功开锁通知次数`);
  }
  assert.ok(reconcileRows.length >= 6, "对账表至少覆盖 6 组场景");
});